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
#endif

#include "gimpagentbridge.h"

#include "gimp-intl.h"


#define ARGS_MAX_CHARS    120
#define RESULT_MAX_CHARS  160


/*  helpers  */

/* One line of at most @max_chars characters: valid UTF-8, control
 * characters as spaces, an ellipsis when cut.
 */
static gchar *
shorten (const gchar *str,
         glong        max_chars)
{
  gchar *valid;
  gchar *p;

  if (! str)
    return NULL;

  valid = g_utf8_make_valid (str, -1);

  for (p = valid; *p; p++)
    if ((guchar) *p < 0x20)
      *p = ' ';

  g_strstrip (valid);

  if (g_utf8_strlen (valid, -1) > max_chars)
    {
      gchar *cut = g_utf8_substring (valid, 0, max_chars - 1);

      g_free (valid);
      valid = g_strconcat (cut, "\342\200\246", NULL); /* … */
      g_free (cut);
    }

  return valid;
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

static JsonObject *
parse_object (const gchar  *data,
              gssize        len,
              GError      **error)
{
  JsonParser *parser = json_parser_new_immutable ();
  JsonObject *object = NULL;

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
  if (! object)
    return NULL;

  if (! json_object_has_member (object, "ts") &&
      ! json_object_has_member (object, "tool") &&
      ! json_object_has_member (object, "event"))
    {
      json_object_unref (object);
      return NULL;
    }

  record = g_slice_new0 (GimpAgentRecord);

  record->ts          = g_strdup (member_string (object, "ts"));
  record->permission  = g_strdup (member_string (object, "permission"));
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

  g_return_val_if_fail (record != NULL, NULL);

  ts = record->ts;

  if (! ts)
    return g_strdup ("");

  if (strlen (ts) < 19 || ts[10] != 'T')
    return shorten (ts, 32);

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
        }
      else
        {
          g_string_append_len (reader->partial, data, stop - data);
        }

      if (! nl)
        break;

      if (! reader->skip_line)
        {
          GimpAgentRecord *record;

          record = gimp_agent_record_parse (reader->partial->str,
                                            reader->partial->len);
          if (record)
            g_ptr_array_add (records, record);
        }

      g_string_truncate (reader->partial, 0);
      reader->skip_line = FALSE;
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

GimpAgentSettings *
gimp_agent_settings_parse (const gchar *data,
                           gssize       len,
                           GPtrArray   *warnings)
{
  GimpAgentSettings *settings = gimp_agent_settings_new_default ();
  JsonObject        *object;
  GError            *error = NULL;
  guint              k;

  g_return_val_if_fail (data != NULL, settings);

  object = parse_object (data, len, &error);

  if (! object)
    {
      /* Like the bridge: an unreadable file means all defaults. */
      if (warnings)
        g_ptr_array_add (warnings,
                         g_strdup_printf (_("Could not read the settings: %s"),
                                          error->message));
      g_clear_error (&error);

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
                             g_strdup_printf (_("Ignoring the invalid setting "
                                                "\"%s\"; GAIMP uses its "
                                                "default"),
                                              name));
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
      if (! g_error_matches (error, G_FILE_ERROR, G_FILE_ERROR_NOENT) &&
          warnings)
        g_ptr_array_add (warnings,
                         g_strdup_printf (_("Could not read the settings: %s"),
                                          error->message));

      settings = gimp_agent_settings_new_default ();
    }

  g_clear_error (&error);
  g_free (data);
  g_free (path);

  return settings;
}

gchar *
gimp_agent_settings_to_data (GimpAgentSettings *settings)
{
  JsonObject    *object;
  JsonNode      *root;
  JsonGenerator *generator;
  gchar         *json;
  gchar         *data;
  GList         *members;
  GList         *list;

  g_return_val_if_fail (settings != NULL, NULL);

  /* Copy, so the settings' own object stays as read. */
  object  = json_object_new ();
  members = json_object_get_members (settings->object);

  for (list = members; list; list = g_list_next (list))
    json_object_set_member (object, list->data,
                            json_object_dup_member (settings->object,
                                                    list->data));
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
  if (g_mkdir_with_parents (directory, 0700) != 0)
    {
      gint err = errno;

      g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (err),
                   _("Could not create the folder '%s': %s"),
                   directory, g_strerror (err));
      return FALSE;
    }

  /* The bridge keeps this folder private (ensure_dir() in the bridge). */
  g_chmod (directory, 0700);

  return TRUE;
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

  if (! ensure_bridge_dir (directory, error))
    return FALSE;

  path = g_build_filename (directory, GIMP_AGENT_SETTINGS_FILENAME, NULL);
  data = gimp_agent_settings_to_data (settings);

  /* A new 0600 file next to it, then rename over: a reader sees the old
   * or the new file, never a partial one (write_json_atomic() in the
   * bridge does the same).
   */
  success = g_file_set_contents_full (path, data, -1,
                                      G_FILE_SET_CONTENTS_CONSISTENT,
                                      0600, error);

  g_free (data);
  g_free (path);

  return success;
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

  info->url        = g_strdup (member_string (object, "url"));
  info->host       = g_strdup (member_string (object, "host"));
  info->permission = g_strdup (member_string (object, "permission"));
  info->token_file = g_strdup (member_string (object, "token_file"));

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
  fd   = g_open (path, O_WRONLY | O_CREAT, 0600);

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
