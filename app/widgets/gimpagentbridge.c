/* GAIMP - AI-native image editor
 * Copyright (C) 2026 The GAIMP authors
 *
 * gimpagentbridge.c
 * Reading and writing the files of the gaimp-mcp bridge plug-in.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <glib/gstdio.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>

#ifdef G_OS_WIN32
#include <windows.h>
#else
#include <signal.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include "gimpagentbridge.h"

#include "gimp-intl.h"


#define ARGS_MAX_CHARS    120
#define RESULT_MAX_CHARS  160
#define FIELD_MAX_CHARS   64
#define JSON_MAX_DEPTH    512


/*  helpers  */

/* Characters that must never reach a label as they are: bidirectional
 * overrides and isolates, zero-width characters, the BOM and the C1
 * controls can make a row read differently from what was logged.
 */
static gboolean
display_unsafe (gunichar c)
{
  return ((c >= 0x7f && c <= 0x9f)     || /* DEL, C1 controls          */
          c == 0x061c                  || /* arabic letter mark        */
          (c >= 0x200b && c <= 0x200f) || /* zero width, LRM, RLM      */
          (c >= 0x202a && c <= 0x202e) || /* embeddings, overrides     */
          (c >= 0x2066 && c <= 0x2069) || /* isolates                  */
          c == 0xfeff);                   /* BOM, zero width no-break  */
}

gchar *
gimp_agent_display_text (const gchar *str,
                         glong        max_chars)
{
  GString     *string;
  gchar       *valid;
  const gchar *p;
  gchar       *text;

  if (! str)
    return NULL;

  valid  = g_utf8_make_valid (str, -1);
  string = g_string_sized_new (strlen (valid));

  for (p = valid; *p; p = g_utf8_next_char (p))
    {
      gunichar c = g_utf8_get_char (p);

      if (c < 0x20 || c == 0x2028 || c == 0x2029)
        g_string_append_c (string, ' ');
      else if (display_unsafe (c))
        g_string_append_unichar (string, 0xfffd);
      else
        g_string_append_len (string, p, g_utf8_next_char (p) - p);
    }

  g_free (valid);

  text = g_strstrip (g_string_free (string, FALSE));

  if (max_chars > 0 && g_utf8_strlen (text, -1) > max_chars)
    {
      gchar *cut = g_utf8_substring (text, 0, max_chars - 1);

      g_free (text);
      text = g_strconcat (cut, "\342\200\246", NULL); /* … */
      g_free (cut);
    }

  return text;
}

static gchar *
shorten (const gchar *str,
         glong        max_chars)
{
  return gimp_agent_display_text (str, max_chars);
}

static const gchar *
member_string (JsonObject  *object,
               const gchar *name)
{
  JsonNode *node = json_object_get_member (object, name);

  if (node && JSON_NODE_HOLDS_VALUE (node) &&
      json_node_get_value_type (node) == G_TYPE_STRING)
    return json_node_get_string (node);

  return NULL;
}

static gboolean
node_is_int (JsonNode *node)
{
  return (node && JSON_NODE_HOLDS_VALUE (node) &&
          json_node_get_value_type (node) == G_TYPE_INT64);
}

static gboolean
node_is_bool (JsonNode *node)
{
  return (node && JSON_NODE_HOLDS_VALUE (node) &&
          json_node_get_value_type (node) == G_TYPE_BOOLEAN);
}

static gboolean
node_is_string (JsonNode *node)
{
  return (node && JSON_NODE_HOLDS_VALUE (node) &&
          json_node_get_value_type (node) == G_TYPE_STRING);
}

static gboolean
node_is_string_list (JsonNode *node)
{
  JsonArray *array;
  guint      i;

  if (! node || ! JSON_NODE_HOLDS_ARRAY (node))
    return FALSE;

  array = json_node_get_array (node);

  for (i = 0; i < json_array_get_length (array); i++)
    if (! node_is_string (json_array_get_element (array, i)))
      return FALSE;

  return TRUE;
}

static gchar **
string_list (JsonNode *node)
{
  JsonArray  *array = json_node_get_array (node);
  GPtrArray  *list  = g_ptr_array_new ();
  guint       i;

  for (i = 0; i < json_array_get_length (array); i++)
    g_ptr_array_add (list,
                     g_strdup (json_array_get_string_element (array, i)));

  g_ptr_array_add (list, NULL);

  return (gchar **) g_ptr_array_free (list, FALSE);
}

static JsonNode *
string_list_node (gchar **list)
{
  JsonArray *array = json_array_new ();
  JsonNode  *node  = json_node_new (JSON_NODE_ARRAY);

  for (; list && *list; list++)
    json_array_add_string_element (array, *list);

  json_node_take_array (node, array);

  return node;
}

static gboolean
strv_equal0 (gchar **a,
             gchar **b)
{
  static gchar *empty[] = { NULL };

  return g_strv_equal ((const gchar * const *) (a ? a : empty),
                       (const gchar * const *) (b ? b : empty));
}

/*  strict JSON  */

/* The bridge parses its files with a strict JSON loader (strict_json_loads()
 * in gaimp_mcp_server.py); json-glib on its own is lenient (comments,
 * single quotes, a BOM, ...).  This check runs first so both sides accept
 * exactly the same files: RFC 8259 JSON in UTF-8, no BOM, no duplicate
 * keys, no NaN/Infinity or numbers out of the double range, no lone
 * surrogates and no U+0000 in strings, at most JSON_MAX_DEPTH levels.
 * plug-ins/gaimp-mcp/tests/strict-json-corpus.json is run by both test
 * suites.
 */

typedef struct
{
  const gchar *start;
  const gchar *p;
  const gchar *end;
  gint         depth;
  GError     **error;
} JsonCheck;

static gboolean
json_check_fail (JsonCheck   *ck,
                 const gchar *reason)
{
  g_set_error (ck->error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
               _("Not valid JSON at byte %" G_GSIZE_FORMAT ": %s"),
               (gsize) (ck->p - ck->start), reason);
  return FALSE;
}

static void
json_check_ws (JsonCheck *ck)
{
  while (ck->p < ck->end &&
         (*ck->p == ' ' || *ck->p == '\t' || *ck->p == '\n' || *ck->p == '\r'))
    ck->p++;
}

static gint
json_check_hex4 (JsonCheck *ck)
{
  gint value = 0;
  gint i;

  if (ck->end - ck->p < 4)
    return -1;

  for (i = 0; i < 4; i++)
    {
      gint digit = g_ascii_xdigit_value (ck->p[i]);

      if (digit < 0)
        return -1;
      value = value * 16 + digit;
    }

  ck->p += 4;

  return value;
}

static gboolean
json_check_string (JsonCheck *ck,
                   GString   *out)
{
  ck->p++; /* the opening quote */

  while (ck->p < ck->end)
    {
      guchar c = (guchar) *ck->p;

      if (c == '"')
        {
          ck->p++;
          return TRUE;
        }
      else if (c < 0x20)
        {
          return json_check_fail (ck, _("control character in a string"));
        }
      else if (c == '\\')
        {
          gint cp;

          ck->p++;
          if (ck->p >= ck->end)
            break;

          switch (*ck->p)
            {
            case '"':  cp = '"';  break;
            case '\\': cp = '\\'; break;
            case '/':  cp = '/';  break;
            case 'b':  cp = '\b'; break;
            case 'f':  cp = '\f'; break;
            case 'n':  cp = '\n'; break;
            case 'r':  cp = '\r'; break;
            case 't':  cp = '\t'; break;

            case 'u':
              ck->p++;
              cp = json_check_hex4 (ck);
              if (cp < 0)
                return json_check_fail (ck, _("bad \\u escape"));

              if (cp >= 0xd800 && cp <= 0xdbff)
                {
                  gint low;

                  if (ck->end - ck->p < 2 || ck->p[0] != '\\' || ck->p[1] != 'u')
                    return json_check_fail (ck, _("lone surrogate"));
                  ck->p += 2;
                  low = json_check_hex4 (ck);
                  if (low < 0xdc00 || low > 0xdfff)
                    return json_check_fail (ck, _("lone surrogate"));
                  cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
                }
              else if (cp >= 0xdc00 && cp <= 0xdfff)
                {
                  return json_check_fail (ck, _("lone surrogate"));
                }
              else if (cp == 0)
                {
                  return json_check_fail (ck, _("U+0000 in a string"));
                }

              if (out)
                g_string_append_unichar (out, cp);
              continue;

            default:
              return json_check_fail (ck, _("bad escape"));
            }

          ck->p++;
          if (out)
            g_string_append_c (out, cp);
        }
      else
        {
          /* Already known to be valid UTF-8. */
          if (out)
            g_string_append_c (out, c);
          ck->p++;
        }
    }

  return json_check_fail (ck, _("unterminated string"));
}

static gboolean
json_check_digits (JsonCheck *ck)
{
  const gchar *first = ck->p;

  while (ck->p < ck->end && g_ascii_isdigit (*ck->p))
    ck->p++;

  return ck->p > first;
}

static gboolean
json_check_number (JsonCheck *ck)
{
  const gchar *first = ck->p;
  gchar       *copy;
  gdouble      value;

  if (*ck->p == '-')
    ck->p++;

  if (ck->p < ck->end && *ck->p == '0')
    ck->p++;
  else if (! (ck->p < ck->end && *ck->p >= '1' && *ck->p <= '9') ||
           ! json_check_digits (ck))
    return json_check_fail (ck, _("bad number"));

  if (ck->p < ck->end && *ck->p == '.')
    {
      ck->p++;
      if (! json_check_digits (ck))
        return json_check_fail (ck, _("bad number"));
    }

  if (ck->p < ck->end && (*ck->p == 'e' || *ck->p == 'E'))
    {
      ck->p++;
      if (ck->p < ck->end && (*ck->p == '+' || *ck->p == '-'))
        ck->p++;
      if (! json_check_digits (ck))
        return json_check_fail (ck, _("bad number"));
    }

  copy  = g_strndup (first, ck->p - first);
  value = g_ascii_strtod (copy, NULL);
  g_free (copy);

  if (! isfinite (value))
    return json_check_fail (ck, _("number out of range"));

  return TRUE;
}

static gboolean
json_check_literal (JsonCheck   *ck,
                    const gchar *word)
{
  gsize len = strlen (word);

  if ((gsize) (ck->end - ck->p) < len || strncmp (ck->p, word, len) != 0)
    return json_check_fail (ck, _("unexpected character"));

  ck->p += len;

  return TRUE;
}

static gboolean json_check_value (JsonCheck *ck);

static gboolean
json_check_object (JsonCheck *ck)
{
  GHashTable *keys;
  GString    *key;
  gboolean    success = FALSE;

  ck->p++; /* { */
  json_check_ws (ck);

  if (ck->p < ck->end && *ck->p == '}')
    {
      ck->p++;
      return TRUE;
    }

  keys = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  key  = g_string_new (NULL);

  while (TRUE)
    {
      if (ck->p >= ck->end || *ck->p != '"')
        {
          json_check_fail (ck, _("expected a quoted key"));
          break;
        }

      g_string_truncate (key, 0);
      if (! json_check_string (ck, key))
        break;

      if (g_hash_table_contains (keys, key->str))
        {
          json_check_fail (ck, _("duplicate key"));
          break;
        }
      g_hash_table_add (keys, g_strdup (key->str));

      json_check_ws (ck);
      if (ck->p >= ck->end || *ck->p != ':')
        {
          json_check_fail (ck, _("expected ':'"));
          break;
        }
      ck->p++;
      json_check_ws (ck);

      if (! json_check_value (ck))
        break;

      json_check_ws (ck);
      if (ck->p < ck->end && *ck->p == ',')
        {
          ck->p++;
          json_check_ws (ck);
          continue;
        }
      if (ck->p < ck->end && *ck->p == '}')
        {
          ck->p++;
          success = TRUE;
          break;
        }

      json_check_fail (ck, _("expected ',' or '}'"));
      break;
    }

  g_string_free (key, TRUE);
  g_hash_table_unref (keys);

  return success;
}

static gboolean
json_check_array (JsonCheck *ck)
{
  ck->p++; /* [ */
  json_check_ws (ck);

  if (ck->p < ck->end && *ck->p == ']')
    {
      ck->p++;
      return TRUE;
    }

  while (TRUE)
    {
      if (! json_check_value (ck))
        return FALSE;

      json_check_ws (ck);
      if (ck->p < ck->end && *ck->p == ',')
        {
          ck->p++;
          json_check_ws (ck);
          continue;
        }
      if (ck->p < ck->end && *ck->p == ']')
        {
          ck->p++;
          return TRUE;
        }

      return json_check_fail (ck, _("expected ',' or ']'"));
    }
}

static gboolean
json_check_value (JsonCheck *ck)
{
  gboolean success;

  if (ck->p >= ck->end)
    return json_check_fail (ck, _("unexpected end"));

  switch (*ck->p)
    {
    case '{':
    case '[':
      if (++ck->depth > JSON_MAX_DEPTH)
        return json_check_fail (ck, _("nested too deeply"));
      success = (*ck->p == '{') ? json_check_object (ck) : json_check_array (ck);
      ck->depth--;
      return success;

    case '"':
      return json_check_string (ck, NULL);

    case 't':
      return json_check_literal (ck, "true");

    case 'f':
      return json_check_literal (ck, "false");

    case 'n':
      return json_check_literal (ck, "null");

    default:
      if (*ck->p == '-' || g_ascii_isdigit (*ck->p))
        return json_check_number (ck);

      return json_check_fail (ck, _("unexpected character"));
    }
}

gboolean
gimp_agent_json_check (const gchar  *data,
                       gssize        len,
                       GError      **error)
{
  JsonCheck ck;

  g_return_val_if_fail (data != NULL || len == 0, FALSE);
  g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

  if (len < 0)
    len = strlen (data);

  ck.start = data;
  ck.p     = data;
  ck.end   = data + len;
  ck.depth = 0;
  ck.error = error;

  if (! g_utf8_validate_len (data, len, NULL))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                           _("Not valid UTF-8"));
      return FALSE;
    }

  if (len >= 3 && memcmp (data, "\357\273\277", 3) == 0)
    return json_check_fail (&ck, _("byte order mark"));

  json_check_ws (&ck);

  if (ck.p >= ck.end)
    return json_check_fail (&ck, _("empty"));

  if (! json_check_value (&ck))
    return FALSE;

  json_check_ws (&ck);

  if (ck.p != ck.end)
    return json_check_fail (&ck, _("more than one JSON value"));

  return TRUE;
}

static JsonObject *
parse_object (const gchar  *data,
              gssize        len,
              GError      **error)
{
  JsonParser *parser;
  JsonObject *object = NULL;

  /* Also keeps json-glib from ever seeing a second top-level value: with
   * json_parser_new_immutable() that is a hard assertion (SIGABRT).
   */
  if (! gimp_agent_json_check (data, len, error))
    return NULL;

  parser = json_parser_new ();

  if (json_parser_load_from_data (parser, data, len, error))
    {
      JsonNode *root = json_parser_get_root (parser);

      if (root && JSON_NODE_HOLDS_OBJECT (root))
        object = json_object_ref (json_node_get_object (root));
      else
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                             _("The top level is not a JSON object"));
    }

  g_object_unref (parser);

  return object;
}


/*  records  */

GimpAgentRecord *
gimp_agent_record_parse (const gchar *line,
                         gssize       len)
{
  GimpAgentRecord *record;
  JsonObject      *object;
  JsonNode        *node;
  const gchar     *str;

  g_return_val_if_fail (line != NULL, NULL);

  if (len < 0)
    len = strlen (line);

  /* Blank lines are not records. */
  while (len > 0 && g_ascii_isspace (line[len - 1]))
    len--;
  if (len == 0)
    return NULL;

  object = parse_object (line, len, NULL);

  if (object &&
      ! json_object_has_member (object, "ts") &&
      ! json_object_has_member (object, "tool") &&
      ! json_object_has_member (object, "event"))
    g_clear_pointer (&object, json_object_unref);

  if (! object)
    {
      /* Shown, not dropped: a call whose record cannot be read must still
       * leave a visible row.
       */
      gchar *snippet = g_strndup (line, MIN (len, 4 * RESULT_MAX_CHARS));

      record = gimp_agent_record_new_unreadable (_("unreadable entry"),
                                                 snippet);
      g_free (snippet);

      return record;
    }

  record = g_slice_new0 (GimpAgentRecord);

  record->ts          = shorten (member_string (object, "ts"), FIELD_MAX_CHARS);
  record->permission  = shorten (member_string (object, "permission"),
                                 FIELD_MAX_CHARS);
  record->undo_step   = shorten (member_string (object, "undo_step"),
                                 RESULT_MAX_CHARS);
  record->duration_ms = -1.0;

  node = json_object_get_member (object, "ok");
  record->ok = node_is_bool (node) && json_node_get_boolean (node);

  node = json_object_get_member (object, "duration_ms");
  if (node && JSON_NODE_HOLDS_VALUE (node) &&
      (json_node_get_value_type (node) == G_TYPE_DOUBLE ||
       json_node_get_value_type (node) == G_TYPE_INT64))
    record->duration_ms = json_node_get_double (node);

  str = member_string (object, "tool");

  if (str)
    {
      record->tool   = shorten (str, RESULT_MAX_CHARS);
      record->client = shorten (member_string (object, "client"),
                                RESULT_MAX_CHARS);

      node = json_object_get_member (object, "args");
      if (node && ! JSON_NODE_HOLDS_NULL (node))
        {
          gchar *json = json_to_string (node, FALSE);

          record->args = shorten (json, ARGS_MAX_CHARS);
          g_free (json);
        }
    }
  else
    {
      /* An event, like {"tool": null, "event": "started", "url": ...}. */
      record->is_event = TRUE;

      str = member_string (object, "event");
      record->tool = shorten (str ? str : "event", RESULT_MAX_CHARS);

      str = member_string (object, "peer");
      record->client = shorten (str ? str : member_string (object, "client"),
                                RESULT_MAX_CHARS);

      str = member_string (object, "url");
      record->args = shorten (str, ARGS_MAX_CHARS);
    }

  str = member_string (object, "error");

  if (str)
    {
      record->result = shorten (str, RESULT_MAX_CHARS);
    }
  else
    {
      node = json_object_get_member (object, "result");

      if (node_is_string_list (node))
        {
          gchar **list = string_list (node);
          gchar  *joined = g_strjoinv (" | ", list);

          record->result = shorten (joined, RESULT_MAX_CHARS);
          g_free (joined);
          g_strfreev (list);
        }
      else if (record->is_event)
        {
          node = json_object_get_member (object, "warnings");

          if (node && JSON_NODE_HOLDS_ARRAY (node) &&
              json_array_get_length (json_node_get_array (node)) > 0)
            {
              guint n = json_array_get_length (json_node_get_array (node));

              record->result = g_strdup_printf (ngettext ("%u warning",
                                                          "%u warnings", n),
                                                n);
            }
        }
    }

  json_object_unref (object);

  return record;
}

GimpAgentRecord *
gimp_agent_record_new_unreadable (const gchar *what,
                                  const gchar *text)
{
  GimpAgentRecord *record = g_slice_new0 (GimpAgentRecord);

  record->tool        = shorten (what, RESULT_MAX_CHARS);
  record->result      = shorten (text, RESULT_MAX_CHARS);
  record->ok          = FALSE;
  record->duration_ms = -1.0;

  return record;
}

void
gimp_agent_record_free (GimpAgentRecord *record)
{
  if (! record)
    return;

  g_free (record->ts);
  g_free (record->client);
  g_free (record->tool);
  g_free (record->args);
  g_free (record->result);
  g_free (record->undo_step);
  g_free (record->permission);

  g_slice_free (GimpAgentRecord, record);
}

/* "HH:MM:SS" for records from @today ("YYYY-MM-DD"), "MM-DD HH:MM:SS"
 * otherwise, the raw stamp if it is not in the bridge's format.
 */
gchar *
gimp_agent_record_time_label (GimpAgentRecord *record,
                              const gchar     *today)
{
  const gchar *ts;
  gint         i;

  g_return_val_if_fail (record != NULL, NULL);

  ts = record->ts;

  if (! ts)
    return g_strdup ("");

  /* Only slice a stamp that is exactly ASCII "YYYY-MM-DDTHH:MM:SS..." */
  for (i = 0; i < 19; i++)
    {
      const gchar sep = "dddd-dd-ddTdd:dd:dd"[i];

      if (sep == 'd' ? ! g_ascii_isdigit (ts[i]) : ts[i] != sep)
        return shorten (ts, 32);
    }

  if (today && strncmp (ts, today, 10) == 0)
    return g_strndup (ts + 11, 8);

  return g_strdup_printf ("%.5s %.8s", ts + 5, ts + 11);
}


/*  log reader  */

struct _GimpAgentLogReader
{
  gchar    *path;
  gboolean  started;
  gboolean  have_id;
  guint64   dev;
  guint64   ino;
  goffset   offset;
  GString  *partial;
  gboolean  skip_line;  /* drop bytes up to the next newline */
  gboolean  too_long;   /* ... and show a row for it          */
};

GimpAgentLogReader *
gimp_agent_log_reader_new (const gchar *path)
{
  GimpAgentLogReader *reader;

  g_return_val_if_fail (path != NULL, NULL);

  reader = g_slice_new0 (GimpAgentLogReader);

  reader->path    = g_strdup (path);
  reader->partial = g_string_new (NULL);

  return reader;
}

void
gimp_agent_log_reader_free (GimpAgentLogReader *reader)
{
  if (! reader)
    return;

  g_free (reader->path);
  g_string_free (reader->partial, TRUE);

  g_slice_free (GimpAgentLogReader, reader);
}

const gchar *
gimp_agent_log_reader_get_path (GimpAgentLogReader *reader)
{
  g_return_val_if_fail (reader != NULL, NULL);

  return reader->path;
}

static void
reader_feed (GimpAgentLogReader *reader,
             const gchar        *data,
             gsize               len,
             GPtrArray          *records)
{
  const gchar *end = data + len;

  while (data < end)
    {
      const gchar *nl = memchr (data, '\n', end - data);
      const gchar *stop = nl ? nl : end;

      if (reader->skip_line)
        {
          /* nothing to keep before the newline */
        }
      else if (reader->partial->len + (stop - data) > GIMP_AGENT_LOG_MAX_LINE)
        {
          g_string_truncate (reader->partial, 0);
          reader->skip_line = TRUE;
          reader->too_long  = TRUE;
        }
      else
        {
          g_string_append_len (reader->partial, data, stop - data);
        }

      if (! nl)
        break;

      if (reader->too_long)
        {
          /* Not the partial first line of a tail read: that one is
           * skipped without a row.
           */
          g_ptr_array_add (records,
                           gimp_agent_record_new_unreadable (_("entry too long"),
                                                             NULL));
        }
      else if (! reader->skip_line)
        {
          GimpAgentRecord *record;

          record = gimp_agent_record_parse (reader->partial->str,
                                            reader->partial->len);
          if (record)
            g_ptr_array_add (records, record);
        }

      g_string_truncate (reader->partial, 0);
      reader->skip_line = FALSE;
      reader->too_long  = FALSE;
      data = nl + 1;
    }
}

/* Read up to @max bytes of @path from *@offset (-1: no limit). */
static gboolean
reader_read_from (GimpAgentLogReader *reader,
                  const gchar        *path,
                  goffset            *offset,
                  gssize              max,
                  GPtrArray          *records,
                  gboolean           *capped,
                  GError            **error)
{
  GFile            *file;
  GFileInputStream *input;
  gchar            *buf;
  gsize             total = 0;
  gboolean          success = TRUE;

  if (capped)
    *capped = FALSE;

  file  = g_file_new_for_path (path);
  input = g_file_read (file, NULL, error);
  g_object_unref (file);

  if (! input)
    return FALSE;

  if (*offset > 0 &&
      ! g_seekable_seek (G_SEEKABLE (input), *offset, G_SEEK_SET, NULL, error))
    {
      g_object_unref (input);
      return FALSE;
    }

  buf = g_malloc (65536);

  while (max < 0 || total < (gsize) max)
    {
      gsize  want = 65536;
      gssize got;

      if (max >= 0 && (gsize) max - total < want)
        want = (gsize) max - total;

      got = g_input_stream_read (G_INPUT_STREAM (input), buf, want, NULL, error);

      if (got < 0)
        {
          success = FALSE;
          break;
        }
      if (got == 0)
        break;

      reader_feed (reader, buf, got, records);
      total   += got;
      *offset += got;
    }

  if (success && capped && max >= 0 && total >= (gsize) max)
    *capped = TRUE;

  g_free (buf);
  g_object_unref (input);

  return success;
}

static gboolean
reader_stat (const gchar *path,
             guint64     *dev,
             guint64     *ino,
             goffset     *size)
{
  GStatBuf st;

  if (g_stat (path, &st) != 0)
    return FALSE;

  *dev  = (guint64) st.st_dev;
  *ino  = (guint64) st.st_ino;
  *size = (goffset) st.st_size;

  return TRUE;
}

GPtrArray *
gimp_agent_log_reader_poll (GimpAgentLogReader  *reader,
                            gboolean            *more,
                            GError             **error)
{
  GPtrArray *records;
  guint64    dev  = 0, ino = 0;
  goffset    size = 0;
  gboolean   exists;
  gboolean   capped = FALSE;

  g_return_val_if_fail (reader != NULL, NULL);

  if (more)
    *more = FALSE;

  records = g_ptr_array_new_with_free_func ((GDestroyNotify) gimp_agent_record_free);

  exists = reader_stat (reader->path, &dev, &ino, &size);

  /* Replaced: the bridge renames a full log to <path>.1 and starts a new
   * one.  Inode numbers are 0 where the platform has none (Windows);
   * there only the size check below can notice it.
   */
  if (reader->have_id && reader->ino != 0 &&
      (! exists || dev != reader->dev || ino != reader->ino))
    {
      gchar   *old = g_strconcat (reader->path, ".1", NULL);
      guint64  odev, oino;
      goffset  osize;

      /* Whatever was appended to the old file before the rename. */
      if (reader_stat (old, &odev, &oino, &osize) &&
          odev == reader->dev && oino == reader->ino && osize > reader->offset)
        reader_read_from (reader, old, &reader->offset, -1, records, NULL, NULL);

      g_free (old);

      g_string_truncate (reader->partial, 0);
      reader->skip_line = FALSE;
      reader->too_long  = FALSE;
      reader->offset    = 0;
      reader->have_id   = FALSE;
      reader->started   = TRUE;
    }

  if (! exists)
    {
      reader->started = TRUE;
      return records;
    }

  if (reader->have_id && size < reader->offset)
    {
      /* Truncated (or, without inode numbers, replaced). */
      g_string_truncate (reader->partial, 0);
      reader->skip_line = FALSE;
      reader->too_long  = FALSE;
      reader->offset    = 0;
    }

  if (! reader->started)
    {
      /* First look at an existing log: only its tail matters. */
      if (size > GIMP_AGENT_LOG_INITIAL_TAIL)
        {
          reader->offset    = size - GIMP_AGENT_LOG_INITIAL_TAIL;
          reader->skip_line = TRUE;
        }

      reader->started = TRUE;
    }

  reader->have_id = TRUE;
  reader->dev     = dev;
  reader->ino     = ino;

  if (size > reader->offset &&
      ! reader_read_from (reader, reader->path, &reader->offset,
                          GIMP_AGENT_LOG_MAX_READ, records, &capped, error))
    {
      g_ptr_array_unref (records);
      return NULL;
    }

  if (more)
    *more = capped;

  return records;
}


/*  settings  */

typedef enum
{
  KEY_BOOL,
  KEY_INT,
  KEY_STRING,
  KEY_LIST
} KeyType;

static const struct
{
  const gchar *name;
  KeyType      type;
  gint64       min;
  gint64       max;
}
known_keys[] =
{
  /* Same keys, types and ranges as DEFAULT_SETTINGS / Settings._load()
   * in gaimp_mcp_server.py.
   */
  { "enabled",         KEY_BOOL,   0, 0     },
  { "port",            KEY_INT,    0, 65535 },
  { "bind",            KEY_STRING, 0, 0     },
  { "allow_remote",    KEY_BOOL,   0, 0     },
  { "allowed_origins", KEY_LIST,   0, 0     },
  { "permission",      KEY_STRING, 0, 0     },
  { "export_dirs",     KEY_LIST,   0, 0     },
  { "open_dirs",       KEY_LIST,   0, 0     },
  { "allowed_hosts",   KEY_LIST,   0, 0     },
  { "call_timeout",    KEY_INT,    1, 3600  },
};

static const gchar * const permission_names[] =
{
  [GIMP_AGENT_PERMISSION_READ_ONLY] = "read-only",
  [GIMP_AGENT_PERMISSION_EDIT]      = "edit",
  [GIMP_AGENT_PERMISSION_FULL]      = "full",
};

const gchar *
gimp_agent_permission_to_string (GimpAgentPermission permission)
{
  if ((guint) permission < G_N_ELEMENTS (permission_names))
    return permission_names[permission];

  return permission_names[GIMP_AGENT_PERMISSION_EDIT];
}

gboolean
gimp_agent_permission_from_string (const gchar         *str,
                                   GimpAgentPermission *permission)
{
  guint i;

  for (i = 0; str && i < G_N_ELEMENTS (permission_names); i++)
    if (strcmp (str, permission_names[i]) == 0)
      {
        if (permission)
          *permission = i;

        return TRUE;
      }

  return FALSE;
}

static gboolean
key_valid (guint     k,
           JsonNode *node)
{
  switch (known_keys[k].type)
    {
    case KEY_BOOL:
      return node_is_bool (node);

    case KEY_INT:
      if (! node_is_int (node))
        return FALSE;
      if (known_keys[k].max > 0 &&
          (json_node_get_int (node) < known_keys[k].min ||
           json_node_get_int (node) > known_keys[k].max))
        return FALSE;
      return TRUE;

    case KEY_STRING:
      if (! node_is_string (node))
        return FALSE;
      if (! strcmp (known_keys[k].name, "permission"))
        return gimp_agent_permission_from_string (json_node_get_string (node),
                                                  NULL);
      return TRUE;

    case KEY_LIST:
      return node_is_string_list (node);
    }

  return FALSE;
}

GimpAgentSettings *
gimp_agent_settings_new_default (void)
{
  GimpAgentSettings *settings = g_slice_new0 (GimpAgentSettings);

  settings->enabled       = TRUE;
  settings->permission    = GIMP_AGENT_PERMISSION_EDIT;
  settings->port          = GIMP_AGENT_DEFAULT_PORT;
  settings->allow_remote  = FALSE;
  settings->export_dirs   = g_new0 (gchar *, 1);
  settings->open_dirs     = g_new0 (gchar *, 1);
  settings->allowed_hosts = g_new0 (gchar *, 1);
  settings->object        = json_object_new ();

  return settings;
}

static void
settings_fail_closed (GimpAgentSettings *settings,
                      GPtrArray         *warnings)
{
  /* Like the bridge: a settings file that exists but cannot be used as a
   * whole keeps the bridge off, never on with defaults the user may have
   * turned off.
   */
  settings->invalid = TRUE;
  settings->enabled = FALSE;

  if (warnings)
    g_ptr_array_add (warnings,
                     g_strdup (_("The bridge stays off until the settings "
                                 "are fixed; saving this page writes a "
                                 "valid file.")));
}

GimpAgentSettings *
gimp_agent_settings_parse (const gchar *data,
                           gssize       len,
                           GPtrArray   *warnings)
{
  GimpAgentSettings *settings = gimp_agent_settings_new_default ();
  JsonObject        *object;
  GError            *error   = NULL;
  gboolean           invalid = FALSE;
  guint              k;

  g_return_val_if_fail (data != NULL, settings);

  object = parse_object (data, len, &error);

  if (! object)
    {
      if (warnings)
        g_ptr_array_add (warnings,
                         g_strdup_printf (_("Could not read the settings: %s"),
                                          error->message));
      g_clear_error (&error);

      settings_fail_closed (settings, warnings);

      return settings;
    }

  json_object_unref (settings->object);
  settings->object = object;

  for (k = 0; k < G_N_ELEMENTS (known_keys); k++)
    {
      const gchar *name = known_keys[k].name;
      JsonNode    *node = json_object_get_member (object, name);

      if (! node)
        continue;

      if (! key_valid (k, node))
        {
          if (warnings)
            g_ptr_array_add (warnings,
                             g_strdup_printf (_("The setting \"%s\" is "
                                                "invalid"),
                                              name));

          /* So that saving writes a file the bridge accepts. */
          json_object_remove_member (object, name);
          invalid = TRUE;
          continue;
        }

      if (! strcmp (name, "enabled"))
        settings->enabled = json_node_get_boolean (node);
      else if (! strcmp (name, "port"))
        settings->port = json_node_get_int (node);
      else if (! strcmp (name, "allow_remote"))
        settings->allow_remote = json_node_get_boolean (node);
      else if (! strcmp (name, "permission"))
        gimp_agent_permission_from_string (json_node_get_string (node),
                                           &settings->permission);
      else if (! strcmp (name, "export_dirs"))
        {
          g_strfreev (settings->export_dirs);
          settings->export_dirs = string_list (node);
        }
      else if (! strcmp (name, "open_dirs"))
        {
          g_strfreev (settings->open_dirs);
          settings->open_dirs = string_list (node);
        }
      else if (! strcmp (name, "allowed_hosts"))
        {
          g_strfreev (settings->allowed_hosts);
          settings->allowed_hosts = string_list (node);
        }
    }

  if (invalid)
    settings_fail_closed (settings, warnings);

  return settings;
}

GimpAgentSettings *
gimp_agent_settings_load (const gchar *directory,
                          GPtrArray   *warnings)
{
  GimpAgentSettings *settings;
  gchar             *path;
  gchar             *data  = NULL;
  gsize              len   = 0;
  GError            *error = NULL;

  g_return_val_if_fail (directory != NULL, NULL);

  path = g_build_filename (directory, GIMP_AGENT_SETTINGS_FILENAME, NULL);

  if (g_file_get_contents (path, &data, &len, &error))
    {
      settings = gimp_agent_settings_parse (data, len, warnings);
    }
  else
    {
      settings = gimp_agent_settings_new_default ();

      /* No file: defaults.  A file that is there but unreadable: off. */
      if (! g_error_matches (error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
        {
          if (warnings)
            g_ptr_array_add (warnings,
                             g_strdup_printf (_("Could not read the settings: %s"),
                                              error->message));

          settings_fail_closed (settings, warnings);
        }
    }

  g_clear_error (&error);
  g_free (data);
  g_free (path);

  return settings;
}

static gboolean
strv_utf8_valid (gchar **list)
{
  for (; list && *list; list++)
    if (! g_utf8_validate (*list, -1, NULL))
      return FALSE;

  return TRUE;
}

/* Every string in a preserved node is valid UTF-8 (json-glib only ever
 * holds what gimp_agent_json_check() passed, but keep the writer honest).
 */
static gboolean
node_utf8_valid (JsonNode *node)
{
  if (JSON_NODE_HOLDS_OBJECT (node))
    {
      JsonObject *object  = json_node_get_object (node);
      GList      *members = json_object_get_members (object);
      GList      *list;
      gboolean    valid   = TRUE;

      for (list = members; list && valid; list = g_list_next (list))
        valid = (g_utf8_validate (list->data, -1, NULL) &&
                 node_utf8_valid (json_object_get_member (object, list->data)));

      g_list_free (members);

      return valid;
    }
  else if (JSON_NODE_HOLDS_ARRAY (node))
    {
      JsonArray *array = json_node_get_array (node);
      guint      i;

      for (i = 0; i < json_array_get_length (array); i++)
        if (! node_utf8_valid (json_array_get_element (array, i)))
          return FALSE;
    }
  else if (node_is_string (node))
    {
      return g_utf8_validate (json_node_get_string (node), -1, NULL);
    }

  return TRUE;
}

gchar *
gimp_agent_settings_to_data (GimpAgentSettings  *settings,
                             GError            **error)
{
  JsonObject    *object;
  JsonNode      *root;
  JsonGenerator *generator;
  gchar         *json;
  gchar         *data;
  GList         *members;
  GList         *list;

  g_return_val_if_fail (settings != NULL, NULL);
  g_return_val_if_fail (error == NULL || *error == NULL, NULL);

  /* The bridge reads the file as strict UTF-8; a folder name in another
   * encoding would make it unreadable and keep the bridge off.
   */
  if (! strv_utf8_valid (settings->export_dirs) ||
      ! strv_utf8_valid (settings->open_dirs)   ||
      ! strv_utf8_valid (settings->allowed_hosts))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                           _("A folder or host name is not valid UTF-8, so "
                             "the settings were not saved."));
      return NULL;
    }

  /* Copy, so the settings' own object stays as read. */
  object  = json_object_new ();
  members = json_object_get_members (settings->object);

  for (list = members; list; list = g_list_next (list))
    {
      JsonNode *node = json_object_dup_member (settings->object, list->data);
      gint      k;

      for (k = 0; k < (gint) G_N_ELEMENTS (known_keys); k++)
        if (! strcmp (known_keys[k].name, list->data))
          break;

      /* Never write back a value the bridge would refuse. */
      if (k < (gint) G_N_ELEMENTS (known_keys) && ! key_valid (k, node))
        {
          json_node_unref (node);
          continue;
        }

      if (! g_utf8_validate (list->data, -1, NULL) || ! node_utf8_valid (node))
        {
          json_node_unref (node);
          continue;
        }

      json_object_set_member (object, list->data, node);
    }
  g_list_free (members);

  json_object_set_boolean_member (object, "enabled", settings->enabled);
  json_object_set_string_member (object, "permission",
                                 gimp_agent_permission_to_string (settings->permission));
  json_object_set_int_member (object, "port", settings->port);
  json_object_set_boolean_member (object, "allow_remote", settings->allow_remote);
  json_object_set_member (object, "export_dirs",
                          string_list_node (settings->export_dirs));
  json_object_set_member (object, "open_dirs",
                          string_list_node (settings->open_dirs));
  json_object_set_member (object, "allowed_hosts",
                          string_list_node (settings->allowed_hosts));

  root = json_node_new (JSON_NODE_OBJECT);
  json_node_take_object (root, object);

  generator = json_generator_new ();
  json_generator_set_pretty (generator, TRUE);
  json_generator_set_indent (generator, 2);
  json_generator_set_root (generator, root);

  json = json_generator_to_data (generator, NULL);
  data = g_strconcat (json, "\n", NULL);

  g_free (json);
  g_object_unref (generator);
  json_node_unref (root);

  return data;
}

static gboolean
ensure_bridge_dir (const gchar  *directory,
                   GError      **error)
{
  GStatBuf st;

  if (g_mkdir_with_parents (directory, 0700) != 0)
    {
      gint err = errno;

      g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (err),
                   _("Could not create the folder '%s': %s"),
                   directory, g_strerror (err));
      return FALSE;
    }

  /* The bridge keeps this folder private (ensure_dir() in the bridge);
   * never chmod whatever a symlink points to.
   */
  if (g_lstat (directory, &st) == 0 && S_ISDIR (st.st_mode))
    g_chmod (directory, 0700);

  return TRUE;
}

static void
sync_dir (const gchar *directory)
{
#if defined(G_OS_UNIX) && defined(O_DIRECTORY)
  /* Make the rename itself durable; best effort. */
  gint fd = g_open (directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);

  if (fd >= 0)
    {
      fsync (fd);
      g_close (fd, NULL);
    }
#endif
}

gboolean
gimp_agent_settings_save (GimpAgentSettings  *settings,
                          const gchar        *directory,
                          GError            **error)
{
  gchar    *path;
  gchar    *data;
  gboolean  success;

  g_return_val_if_fail (settings != NULL, FALSE);
  g_return_val_if_fail (directory != NULL, FALSE);
  g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

  data = gimp_agent_settings_to_data (settings, error);
  if (! data)
    return FALSE;

  if (! ensure_bridge_dir (directory, error))
    {
      g_free (data);
      return FALSE;
    }

  path = g_build_filename (directory, GIMP_AGENT_SETTINGS_FILENAME, NULL);

  /* A new 0600 file next to it, then rename over: a reader sees the old
   * or the new file, never a partial one (write_json_atomic() in the
   * bridge does the same).
   */
  success = g_file_set_contents_full (path, data, -1,
                                      G_FILE_SET_CONTENTS_CONSISTENT,
                                      0600, error);
  if (success)
    sync_dir (directory);

  g_free (data);
  g_free (path);

  return success;
}

#if defined(O_NOFOLLOW)
#define BACKUP_NOFOLLOW O_NOFOLLOW
#else
#define BACKUP_NOFOLLOW 0
#endif
#if defined(O_NONBLOCK)
#define BACKUP_NONBLOCK O_NONBLOCK
#else
#define BACKUP_NONBLOCK 0
#endif
#if defined(O_CLOEXEC)
#define BACKUP_CLOEXEC O_CLOEXEC
#else
#define BACKUP_CLOEXEC 0
#endif

/* settings.json is small; anything much larger is not a settings file. */
#define BACKUP_MAX_BYTES (4 * 1024 * 1024)

/* Keeps one older copy: an existing regular <file>.bak becomes
 * <file>.bak.1, so a second bad save does not lose the first original.
 * Anything else at <file>.bak (a symlink, say) is removed, never
 * written through.  Afterwards nothing is at @backup.
 */
gboolean
gimp_agent_backup_rotate (const gchar  *backup,
                          GError      **error)
{
  GStatBuf  st;
  gchar    *older;
  gint      err = 0;

  g_return_val_if_fail (backup != NULL, FALSE);

  if (g_lstat (backup, &st) != 0)
    {
      if (errno == ENOENT)
        return TRUE;
      err = errno;
    }
  else if (S_ISREG (st.st_mode))
    {
      older = g_strconcat (backup, ".1", NULL);
      if (g_rename (backup, older) != 0)
        err = errno;
      /* A copy made by an older build may be readable by others. */
      else if ((st.st_mode & 0077) && g_chmod (older, 0600) != 0)
        err = errno;
      g_free (older);
    }
  else if (g_unlink (backup) != 0 && errno != ENOENT)
    {
      err = errno;
    }

  if (err)
    {
      g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (err),
                   _("Could not keep a copy in '%s': %s"),
                   backup, g_strerror (err));
      return FALSE;
    }

  return TRUE;
}

/* Tells the user what to do about a settings file GAIMP cannot copy. */
static void
backup_refused (const gchar  *path,
                gboolean      too_large,
                GError      **error)
{
  if (too_large)
    g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
                 _("'%s' is larger than %d MiB, so it is not a settings "
                   "file GAIMP can keep a copy of before replacing it.  "
                   "Move it elsewhere or delete it, then save again."),
                 path, BACKUP_MAX_BYTES / (1024 * 1024));
  else
    g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
                 _("'%s' is not a regular file, so GAIMP cannot keep a "
                   "copy of it before replacing it.  Move it elsewhere or "
                   "delete it, then save again."),
                 path);
}

gboolean
gimp_agent_settings_backup (const gchar  *directory,
                            GError      **error)
{
  gchar    *path;
  gchar    *backup;
  GString  *data;
  GStatBuf  st;
#ifndef G_OS_WIN32
  struct stat fst;
  gint      fd;
#endif
  gboolean  success = FALSE;

  g_return_val_if_fail (directory != NULL, FALSE);
  g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

  path   = g_build_filename (directory, GIMP_AGENT_SETTINGS_FILENAME, NULL);
  backup = g_strconcat (path, GIMP_AGENT_SETTINGS_BACKUP_SUFFIX, NULL);

  /* Never follow a symlink: saving renames over the link itself, so
   * whatever it points to is left as it is and needs no copy.
   */
  if (g_lstat (path, &st) != 0)
    {
      gint err = errno;

      if (err == ENOENT)
        success = TRUE;
      else
        g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (err),
                     _("Could not keep a copy of '%s': %s"),
                     path, g_strerror (err));
      goto out;
    }

#ifdef S_ISLNK
  if (S_ISLNK (st.st_mode))
    {
      success = TRUE;
      goto out;
    }
#endif

#ifdef G_OS_WIN32
  {
    gchar *contents = NULL;
    gsize  len      = 0;

    if (! g_file_get_contents (path, &contents, &len, error))
      goto out;

    data    = g_string_new_len (contents, len);
    success = TRUE;
    g_free (contents);
  }
#else
  fd = g_open (path,
               O_RDONLY | BACKUP_NOFOLLOW | BACKUP_NONBLOCK | BACKUP_CLOEXEC,
               0);
  if (fd < 0)
    {
      gint err = errno;

      g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (err),
                   _("Could not keep a copy of '%s': %s"),
                   path, g_strerror (err));
      goto out;
    }

  if (fstat (fd, &fst) != 0)
    {
      gint err = errno;

      g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (err),
                   _("Could not keep a copy of '%s': %s"),
                   path, g_strerror (err));
      g_close (fd, NULL);
      goto out;
    }

  if (! S_ISREG (fst.st_mode) || fst.st_size > BACKUP_MAX_BYTES)
    {
      backup_refused (path, S_ISREG (fst.st_mode), error);
      g_close (fd, NULL);
      goto out;
    }

  data = g_string_sized_new ((gsize) fst.st_size + 1);

  while (data->len <= BACKUP_MAX_BYTES)
    {
      gchar   buf[8192];
      gssize  n = read (fd, buf, sizeof (buf));

      if (n < 0 && errno == EINTR)
        continue;

      if (n < 0)
        {
          gint err = errno;

          g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (err),
                       _("Could not keep a copy of '%s': %s"),
                       path, g_strerror (err));
          break;
        }

      if (n == 0)
        {
          success = TRUE;
          break;
        }

      g_string_append_len (data, buf, n);
    }
  g_close (fd, NULL);

  if (! success && data->len > BACKUP_MAX_BYTES)
    backup_refused (path, TRUE, error);

#endif

  /* A new 0600 file.  An old .bak is kept as .bak.1; a symlink
   * planted there is removed: it is never written through, and its
   * permissions are never carried over.
   */
  if (success)
    success = gimp_agent_backup_rotate (backup, error);

  if (success)
    {
      success = g_file_set_contents_full (backup, data->str,
                                          (gssize) data->len,
                                          G_FILE_SET_CONTENTS_CONSISTENT,
                                          0600, error);
      if (success)
        sync_dir (directory);
    }

  g_string_free (data, TRUE);

 out:
  g_free (backup);
  g_free (path);

  return success;
}

gboolean
gimp_agent_settings_needs_save (GimpAgentSettings *orig,
                                GimpAgentSettings *edited,
                                gboolean           shown,
                                gboolean           touched)
{
  g_return_val_if_fail (orig != NULL && edited != NULL, FALSE);

  /* Nothing done on the page: leave the file exactly as it is, valid or
   * not, so that hand edits survive pressing OK elsewhere.
   */
  if (! touched)
    return FALSE;

  /* An unusable file is replaced only after the user saw the page (and
   * its warning) and changed something there.
   */
  if (orig->invalid)
    return shown;

  return ! gimp_agent_settings_equal (orig, edited);
}

gboolean
gimp_agent_settings_equal (GimpAgentSettings *a,
                           GimpAgentSettings *b)
{
  g_return_val_if_fail (a != NULL && b != NULL, FALSE);

  return (a->enabled      == b->enabled      &&
          a->permission   == b->permission   &&
          a->port         == b->port         &&
          a->allow_remote == b->allow_remote &&
          strv_equal0 (a->export_dirs,   b->export_dirs) &&
          strv_equal0 (a->open_dirs,     b->open_dirs)   &&
          strv_equal0 (a->allowed_hosts, b->allowed_hosts));
}

void
gimp_agent_settings_free (GimpAgentSettings *settings)
{
  if (! settings)
    return;

  g_strfreev (settings->export_dirs);
  g_strfreev (settings->open_dirs);
  g_strfreev (settings->allowed_hosts);
  json_object_unref (settings->object);

  g_slice_free (GimpAgentSettings, settings);
}

static gchar *
normalize_folder (const gchar *path)
{
  gchar *canon = g_canonicalize_filename (path, NULL);

#ifdef G_OS_WIN32
  {
    gchar *folded = g_utf8_casefold (canon, -1);

    g_free (canon);
    canon = folded;
  }
#endif

  return canon;
}

static gboolean
folder_inside (const gchar *path,
               const gchar *root)
{
  gchar    *p = normalize_folder (path);
  gchar    *r = normalize_folder (root);
  gsize     rlen = strlen (r);
  gboolean  inside;

  while (rlen > 1 && G_IS_DIR_SEPARATOR (r[rlen - 1]))
    r[--rlen] = '\0';

  inside = (strcmp (p, r) == 0 ||
            (g_str_has_prefix (p, r) && G_IS_DIR_SEPARATOR (p[rlen])));

  g_free (p);
  g_free (r);

  return inside;
}

const gchar *
gimp_agent_folder_problem (const gchar *path,
                           const gchar *gimp_dir)
{
  g_return_val_if_fail (path != NULL, NULL);

  if (! *path)
    return _("The folder name is empty.");

  if (strstr (path, "://") || ! g_path_is_absolute (path))
    return _("Not an absolute local folder; the bridge ignores it.");

  if (gimp_dir)
    {
      gboolean inside = folder_inside (path, gimp_dir);

#ifndef G_OS_WIN32
      if (! inside)
        {
          /* Also through symlinks, like the bridge's realpath(). */
          gchar *real_path = realpath (path, NULL);
          gchar *real_root = realpath (gimp_dir, NULL);

          if (real_path && real_root)
            inside = folder_inside (real_path, real_root);

          free (real_path);
          free (real_root);
        }
#endif

      if (inside)
        return _("Inside the GAIMP configuration folder; the bridge never "
                 "lets agents write or read there, so it ignores it.");
    }

  return NULL;
}


/*  server.json  */

static gboolean
pid_alive (gint64 pid)
{
  if (pid <= 0 || pid > G_MAXINT32)
    return FALSE;

#ifdef G_OS_WIN32
  {
    HANDLE   process;
    DWORD    code  = 0;
    gboolean alive = FALSE;

    process = OpenProcess (PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                           (DWORD) pid);
    if (process)
      {
        alive = (GetExitCodeProcess (process, &code) && code == STILL_ACTIVE);
        CloseHandle (process);
      }

    return alive;
  }
#else
  if (kill ((pid_t) pid, 0) == 0)
    return TRUE;

  /* EPERM: it exists, it is just not ours. */
  return errno == EPERM;
#endif
}

GimpAgentServerInfo *
gimp_agent_server_info_parse (const gchar *data,
                              gssize       len)
{
  GimpAgentServerInfo *info;
  JsonObject          *object;
  JsonNode            *node;

  g_return_val_if_fail (data != NULL, NULL);

  object = parse_object (data, len, NULL);
  if (! object)
    return NULL;

  info = g_slice_new0 (GimpAgentServerInfo);

  /* Only ever shown (and copied as text), never opened. */
  info->url        = shorten (member_string (object, "url"), -1);
  info->host       = shorten (member_string (object, "host"), -1);
  info->permission = shorten (member_string (object, "permission"),
                              FIELD_MAX_CHARS);
  info->token_file = shorten (member_string (object, "token_file"), -1);

  node = json_object_get_member (object, "port");
  if (node_is_int (node))
    info->port = json_node_get_int (node);

  node = json_object_get_member (object, "pid");
  if (node_is_int (node))
    info->pid = json_node_get_int (node);

  node = json_object_get_member (object, "remote");
  info->remote = node_is_bool (node) && json_node_get_boolean (node);

  json_object_unref (object);

  return info;
}

GimpAgentServerInfo *
gimp_agent_server_info_load (const gchar *directory)
{
  GimpAgentServerInfo *info = NULL;
  gchar               *path;
  gchar               *data = NULL;
  gsize                len;

  g_return_val_if_fail (directory != NULL, NULL);

  path = g_build_filename (directory, GIMP_AGENT_SERVER_FILENAME, NULL);

  if (g_file_get_contents (path, &data, &len, NULL))
    {
      info = gimp_agent_server_info_parse (data, len);

      /* server.json is removed when the bridge exits cleanly; after a
       * crash it stays, so check that the process is still there.
       */
      if (info)
        info->running = pid_alive (info->pid);
    }

  g_free (data);
  g_free (path);

  return info;
}

void
gimp_agent_server_info_free (GimpAgentServerInfo *info)
{
  if (! info)
    return;

  g_free (info->url);
  g_free (info->host);
  g_free (info->permission);
  g_free (info->token_file);

  g_slice_free (GimpAgentServerInfo, info);
}


/*  token  */

/* Never follow a symlink planted where the marker goes. */
#if defined(O_NOFOLLOW) && defined(O_CLOEXEC)
#define MARKER_FLAGS (O_NOFOLLOW | O_CLOEXEC)
#elif defined(O_NOFOLLOW)
#define MARKER_FLAGS O_NOFOLLOW
#else
#define MARKER_FLAGS 0
#endif

gboolean
gimp_agent_request_token_regenerate (const gchar  *directory,
                                     GError      **error)
{
  gchar *path;
  gint   fd;

  g_return_val_if_fail (directory != NULL, FALSE);
  g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

  if (! ensure_bridge_dir (directory, error))
    return FALSE;

  /* An empty marker; the bridge makes the new token itself (with
   * Python's secrets module) the next time it starts, see
   * _regenerate_token_if_asked() in gaimp_mcp_server.py.
   */
  path = g_build_filename (directory, GIMP_AGENT_TOKEN_REGENERATE, NULL);
  fd   = g_open (path, O_WRONLY | O_CREAT | MARKER_FLAGS, 0600);

  if (fd < 0)
    {
      gint err = errno;

      g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (err),
                   _("Could not write '%s': %s"), path, g_strerror (err));
      g_free (path);

      return FALSE;
    }

  g_close (fd, NULL);
  g_free (path);

  return TRUE;
}

gboolean
gimp_agent_token_regenerate_pending (const gchar *directory)
{
  gchar    *path;
  gboolean  pending;

  g_return_val_if_fail (directory != NULL, FALSE);

  path    = g_build_filename (directory, GIMP_AGENT_TOKEN_REGENERATE, NULL);
  pending = g_file_test (path, G_FILE_TEST_EXISTS);
  g_free (path);

  return pending;
}
