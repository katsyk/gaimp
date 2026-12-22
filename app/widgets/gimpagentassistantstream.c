/* GAIMP - AI-native image editor
 * Copyright (C) 2026 The GAIMP authors
 *
 * gimpagentassistantstream.c
 * Running an agent CLI headless for the AI Assistant dockable: its
 * command line, and its JSON-lines output turned into rows to show.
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

#include <string.h>

#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include "gimpagentbridge.h"
#include "gimpagentconnect.h"
#include "gimpagentassistantstream.h"

#include "gimp-intl.h"


/* How much of each thing is shown (characters). */
#define TEXT_LINE_CHARS     500
#define TEXT_MAX_LINES      60
#define ARGS_CHARS          300
#define RESULT_CHARS        300
#define ERROR_CHARS         1000
#define UNPARSED_CHARS      200
#define SESSION_ID_MAX      128


struct _GimpAgentStream
{
  GimpAgentBackend  backend;
  gsize             max_line;
  GString          *line;
  gboolean          overlong;    /* dropping the rest of a long line   */
  gsize             dropped;     /* bytes of it dropped so far         */
  GPtrArray        *rows;
  GHashTable       *tools;       /* tool call ID -> tool name          */
  gchar            *session_id;
  GimpAgentRowKind  last_kind;
  gboolean          have_last;
};

typedef void (* EventFunc) (GimpAgentStream *stream,
                            JsonObject      *event);

typedef struct
{
  const gchar *type;
  EventFunc    func;
} EventHandler;


/*  Rows  */

static void
row_free (GimpAgentRow *row)
{
  g_free (row->text);
  g_slice_free (GimpAgentRow, row);
}

/* Takes @text, which must already be safe to show. */
static void
add_row_take (GimpAgentStream  *stream,
              GimpAgentRowKind  kind,
              gchar            *text,
              gboolean          append)
{
  GimpAgentRow *row;

  if (! text)
    return;

  if (! *text && ! append)
    {
      g_free (text);
      return;
    }

  row         = g_slice_new0 (GimpAgentRow);
  row->kind   = kind;
  row->text   = text;
  row->append = append && stream->have_last && stream->last_kind == kind;

  g_ptr_array_add (stream->rows, row);

  stream->last_kind = kind;
  stream->have_last = TRUE;
}

/* One line, shortened and made safe. */
static void
add_row (GimpAgentStream  *stream,
         GimpAgentRowKind  kind,
         const gchar      *text,
         glong             max_chars)
{
  if (text)
    add_row_take (stream, kind, gimp_agent_display_text (text, max_chars),
                  FALSE);
}

/* Several lines, each made safe on its own. */
static gchar *
display_lines (const gchar *text)
{
  gchar   **lines;
  GString  *out;
  gint      i;

  lines = g_strsplit (text, "\n", TEXT_MAX_LINES + 1);
  out   = g_string_new (NULL);

  for (i = 0; lines[i]; i++)
    {
      gchar *line;

      if (i == TEXT_MAX_LINES)
        {
          g_string_append (out, "\342\200\246"); /* … */
          break;
        }

      line = gimp_agent_display_text (lines[i], TEXT_LINE_CHARS);
      if (i > 0)
        g_string_append_c (out, '\n');
      g_string_append (out, line);
      g_free (line);
    }

  g_strfreev (lines);

  /* No blank lines at either end. */
  while (out->len && out->str[out->len - 1] == '\n')
    g_string_truncate (out, out->len - 1);
  while (out->len && out->str[0] == '\n')
    g_string_erase (out, 0, 1);

  return g_string_free (out, FALSE);
}

/* A piece of a message that comes in pieces: only made safe (and
 * bounded), not trimmed, so that the spaces between pieces stay.
 */
static gchar *
display_piece (const gchar *text)
{
  GString     *out   = g_string_new (NULL);
  gchar       *valid = g_utf8_make_valid (text, -1);
  const gchar *p;
  glong        n     = 0;

  for (p = valid; *p; p = g_utf8_next_char (p), n++)
    {
      gunichar  c = g_utf8_get_char (p);
      gchar     one[8] = { 0 };
      gchar    *safe;

      if (n == TEXT_LINE_CHARS * TEXT_MAX_LINES)
        {
          g_string_append (out, "\342\200\246"); /* … */
          break;
        }

      if (c == '\n' || c == ' ')
        {
          g_string_append_c (out, (gchar) c);
          continue;
        }

      /* The same rules as for everything else shown. */
      g_unichar_to_utf8 (c, one);
      safe = gimp_agent_display_text (one, 0);
      g_string_append (out, *safe ? safe : " ");
      g_free (safe);
    }

  g_free (valid);

  return g_string_free (out, FALSE);
}

static void
add_text (GimpAgentStream *stream,
          const gchar     *text,
          gboolean         piece)
{
  if (! text)
    return;

  if (piece)
    {
      gchar *safe = display_piece (text);

      /* A new message does not start with blank space. */
      if (! (stream->have_last && stream->last_kind == GIMP_AGENT_ROW_TEXT))
        {
          gchar *start = safe;

          while (*start == ' ' || *start == '\n')
            start++;
          memmove (safe, start, strlen (start) + 1);
        }

      add_row_take (stream, GIMP_AGENT_ROW_TEXT, safe, TRUE);
    }
  else
    {
      add_row_take (stream, GIMP_AGENT_ROW_TEXT, display_lines (text), FALSE);
    }
}


/*  JSON helpers  */

static const gchar *
get_string (JsonObject  *object,
            const gchar *name)
{
  JsonNode *node;

  if (! object)
    return NULL;

  node = json_object_get_member (object, name);

  if (node && JSON_NODE_HOLDS_VALUE (node) &&
      json_node_get_value_type (node) == G_TYPE_STRING)
    return json_node_get_string (node);

  return NULL;
}

static JsonObject *
get_object (JsonObject  *object,
            const gchar *name)
{
  JsonNode *node;

  if (! object)
    return NULL;

  node = json_object_get_member (object, name);

  if (node && JSON_NODE_HOLDS_OBJECT (node))
    return json_node_get_object (node);

  return NULL;
}

static JsonArray *
get_array (JsonObject  *object,
           const gchar *name)
{
  JsonNode *node;

  if (! object)
    return NULL;

  node = json_object_get_member (object, name);

  if (node && JSON_NODE_HOLDS_ARRAY (node))
    return json_node_get_array (node);

  return NULL;
}

static gboolean
get_number (JsonObject  *object,
            const gchar *name,
            gdouble     *value)
{
  JsonNode *node;
  GType     type;

  if (! object)
    return FALSE;

  node = json_object_get_member (object, name);

  if (! node || ! JSON_NODE_HOLDS_VALUE (node))
    return FALSE;

  type = json_node_get_value_type (node);

  if (type == G_TYPE_INT64)
    *value = json_node_get_int (node);
  else if (type == G_TYPE_DOUBLE)
    *value = json_node_get_double (node);
  else
    return FALSE;

  return TRUE;
}

static gboolean
get_bool (JsonObject  *object,
          const gchar *name)
{
  JsonNode *node;

  if (! object)
    return FALSE;

  node = json_object_get_member (object, name);

  return (node && JSON_NODE_HOLDS_VALUE (node) &&
          json_node_get_value_type (node) == G_TYPE_BOOLEAN &&
          json_node_get_boolean (node));
}

/* @node as compact JSON, or its text if it is a string. */
static gchar *
node_text (JsonNode *node)
{
  if (! node || JSON_NODE_HOLDS_NULL (node))
    return NULL;

  if (JSON_NODE_HOLDS_VALUE (node) &&
      json_node_get_value_type (node) == G_TYPE_STRING)
    return g_strdup (json_node_get_string (node));

  return json_to_string (node, FALSE);
}

static gchar *
member_text (JsonObject  *object,
             const gchar *name)
{
  if (! object)
    return NULL;

  return node_text (json_object_get_member (object, name));
}

/* MCP-style content: a string, or a list of {"type": "text", "text": …}
 * blocks (other blocks, such as images, are named).
 */
static gchar *
content_text (JsonNode *node)
{
  JsonArray *array;
  GString   *out;
  guint      i;

  if (! node || ! JSON_NODE_HOLDS_ARRAY (node))
    return node_text (node);

  array = json_node_get_array (node);
  out   = g_string_new (NULL);

  for (i = 0; i < json_array_get_length (array); i++)
    {
      JsonNode    *item = json_array_get_element (array, i);
      JsonObject  *block;
      const gchar *type;

      if (! JSON_NODE_HOLDS_OBJECT (item))
        continue;

      block = json_node_get_object (item);
      type  = get_string (block, "type");

      if (out->len)
        g_string_append_c (out, ' ');

      if (! g_strcmp0 (type, "text") && get_string (block, "text"))
        g_string_append (out, get_string (block, "text"));
      else if (type)
        g_string_append_printf (out, "[%s]", type);
    }

  return g_string_free (out, FALSE);
}

static void
remember_tool (GimpAgentStream *stream,
               const gchar     *id,
               const gchar     *name)
{
  if (id && name && g_hash_table_size (stream->tools) < 4096)
    g_hash_table_insert (stream->tools, g_strdup (id), g_strdup (name));
}

static const gchar *
tool_name (GimpAgentStream *stream,
           const gchar     *id)
{
  const gchar *name = id ? g_hash_table_lookup (stream->tools, id) : NULL;

  return name ? name : _("tool");
}

static void
add_tool_call (GimpAgentStream *stream,
               const gchar     *name,
               JsonNode        *args)
{
  gchar *json = node_text (args);
  gchar *line;

  if (json && (! strcmp (json, "{}") || ! *json))
    g_clear_pointer (&json, g_free);

  line = json ? g_strdup_printf ("%s %s", name ? name : _("tool"), json) :
                g_strdup (name ? name : _("tool"));

  add_row (stream, GIMP_AGENT_ROW_TOOL_CALL, line, ARGS_CHARS);

  g_free (line);
  g_free (json);
}

static void
add_tool_result (GimpAgentStream *stream,
                 const gchar     *name,
                 const gchar     *text,
                 gboolean         failed)
{
  gchar *line;

  if (failed)
    line = g_strdup_printf (_("%s failed: %s"), name, text ? text : "");
  else if (text && *text)
    line = g_strdup_printf ("%s: %s", name, text);
  else
    line = g_strdup_printf (_("%s: done"), name);

  add_row (stream,
           failed ? GIMP_AGENT_ROW_ERROR : GIMP_AGENT_ROW_TOOL_RESULT,
           line, failed ? ERROR_CHARS : RESULT_CHARS);

  g_free (line);
}

static void
set_session (GimpAgentStream *stream,
             const gchar     *id)
{
  if (id && gimp_agent_session_id_valid (id) &&
      g_strcmp0 (id, stream->session_id))
    {
      g_free (stream->session_id);
      stream->session_id = g_strdup (id);
    }
}

/* "3 turns · $0.0761 · 11.2 s · 1608 tokens out" from what is known. */
static void
add_summary (GimpAgentStream *stream,
             gdouble          turns,
             gdouble          cost,
             gdouble          seconds,
             gdouble          tokens_in,
             gdouble          tokens_out)
{
  GString *out = g_string_new (_("Finished"));

  if (turns >= 0)
    {
      g_string_append (out, " · ");
      g_string_append_printf (out,
                              /* TRANSLATORS: number of agent turns */
                              ngettext ("%d turn", "%d turns", (gint) turns),
                              (gint) turns);
    }
  if (cost >= 0)
    g_string_append_printf (out, " · $%.4f", cost);
  if (seconds >= 0)
    g_string_append_printf (out, " · %.1f s", seconds);
  if (tokens_in >= 0)
    g_string_append_printf (out, _(" · %.0f tokens in"), tokens_in);
  if (tokens_out >= 0)
    g_string_append_printf (out, _(" · %.0f tokens out"), tokens_out);

  add_row (stream, GIMP_AGENT_ROW_SUMMARY, out->str, ERROR_CHARS);
  g_string_free (out, TRUE);
}

static void
add_error_object (GimpAgentStream *stream,
                  JsonObject      *object,
                  const gchar     *fallback)
{
  const gchar *message = get_string (object, "message");
  gchar       *text    = message ? NULL : member_text (object, "error");

  add_row (stream, GIMP_AGENT_ROW_ERROR,
           message ? message : (text ? text : fallback), ERROR_CHARS);
  g_free (text);
}


/*  Claude Code: claude -p --output-format stream-json --verbose
 *  Lines: {"type": "system", "subtype": "init", "session_id", "model"},
 *  {"type": "assistant", "message": {"content": [text | tool_use |
 *  thinking]}}, {"type": "user", "message": {"content": [tool_result]}},
 *  {"type": "result", "subtype", "is_error", "num_turns",
 *  "total_cost_usd", "duration_ms", "usage", "result"}.
 */

/* {"session_id", "model"}: the run started. */
static void
add_started (GimpAgentStream *stream,
             JsonObject      *event)
{
  set_session (stream, get_string (event, "session_id"));

  if (get_string (event, "model"))
    {
      gchar *text = g_strdup_printf (_("Started (model %s)"),
                                     get_string (event, "model"));

      add_row (stream, GIMP_AGENT_ROW_INFO, text, ARGS_CHARS);
      g_free (text);
    }
  else
    {
      add_row (stream, GIMP_AGENT_ROW_INFO, _("Started"), ARGS_CHARS);
    }
}

static void
claude_system (GimpAgentStream *stream,
               JsonObject      *event)
{
  const gchar *subtype = get_string (event, "subtype");

  if (! g_strcmp0 (subtype, "init"))
    {
      add_started (stream, event);
    }
  else if (! g_strcmp0 (subtype, "notice") &&
           gimp_agent_backend_is_direct (stream->backend) &&
           get_string (event, "message"))
    {
      /* The helper's notes: an answer cut off at the output limit,
       * a refusal, the tool call cap.
       */
      add_row (stream, GIMP_AGENT_ROW_INFO, get_string (event, "message"),
               ERROR_CHARS);
    }
}

static JsonArray *
claude_content (JsonObject *event)
{
  return get_array (get_object (event, "message"), "content");
}

static void
claude_assistant (GimpAgentStream *stream,
                  JsonObject      *event)
{
  JsonArray *content = claude_content (event);
  guint      i;

  for (i = 0; content && i < json_array_get_length (content); i++)
    {
      JsonNode    *node = json_array_get_element (content, i);
      JsonObject  *block;
      const gchar *type;

      if (! JSON_NODE_HOLDS_OBJECT (node))
        continue;

      block = json_node_get_object (node);
      type  = get_string (block, "type");

      if (! g_strcmp0 (type, "text"))
        {
          add_text (stream, get_string (block, "text"), FALSE);
        }
      else if (! g_strcmp0 (type, "tool_use"))
        {
          remember_tool (stream, get_string (block, "id"),
                         get_string (block, "name"));
          add_tool_call (stream, get_string (block, "name"),
                         json_object_get_member (block, "input"));
        }
      /* "thinking" and anything new: not shown. */
    }
}

static void
claude_user (GimpAgentStream *stream,
             JsonObject      *event)
{
  JsonArray *content = claude_content (event);
  guint      i;

  for (i = 0; content && i < json_array_get_length (content); i++)
    {
      JsonNode   *node = json_array_get_element (content, i);
      JsonObject *block;
      gchar      *text;

      if (! JSON_NODE_HOLDS_OBJECT (node))
        continue;

      block = json_node_get_object (node);

      if (g_strcmp0 (get_string (block, "type"), "tool_result"))
        continue;

      text = content_text (json_object_get_member (block, "content"));
      add_tool_result (stream,
                       tool_name (stream, get_string (block, "tool_use_id")),
                       text, get_bool (block, "is_error"));
      g_free (text);
    }
}

static void
claude_result (GimpAgentStream *stream,
               JsonObject      *event)
{
  JsonObject *usage = get_object (event, "usage");
  gdouble     turns = -1, cost = -1, ms = -1, in = -1, out = -1;
  gdouble     cache;

  set_session (stream, get_string (event, "session_id"));

  if (get_bool (event, "is_error") ||
      (get_string (event, "subtype") &&
       g_strcmp0 (get_string (event, "subtype"), "success")))
    {
      const gchar *result  = get_string (event, "result");
      const gchar *subtype = get_string (event, "subtype");
      gchar       *text;

      text = g_strdup_printf (_("The run failed (%s)%s%s"),
                              subtype ? subtype : _("error"),
                              result ? ": " : "", result ? result : "");
      add_row (stream, GIMP_AGENT_ROW_ERROR, text, ERROR_CHARS);
      g_free (text);
    }

  get_number (event, "num_turns", &turns);
  get_number (event, "total_cost_usd", &cost);
  get_number (event, "duration_ms", &ms);

  if (get_number (usage, "input_tokens", &in))
    {
      if (get_number (usage, "cache_read_input_tokens", &cache))
        in += cache;
      if (get_number (usage, "cache_creation_input_tokens", &cache))
        in += cache;
    }
  get_number (usage, "output_tokens", &out);

  add_summary (stream, turns, cost, ms >= 0 ? ms / 1000.0 : -1, in, out);
}

static const EventHandler claude_handlers[] =
{
  { "system",    claude_system    },
  { "assistant", claude_assistant },
  { "user",      claude_user      },
  { "result",    claude_result    },
  { NULL,        NULL             }
};


/*  Codex: codex exec --json
 *  Lines: {"type": "thread.started", "thread_id"}, "turn.started",
 *  {"type": "turn.completed", "usage"}, {"type": "turn.failed",
 *  "error": {"message"}}, {"type": "error", "message"},
 *  {"type": "item.started" | "item.updated" | "item.completed",
 *  "item": {"type": agent_message | reasoning | command_execution |
 *  file_change | mcp_tool_call | web_search | todo_list | error, …}}.
 */

static void
codex_thread_started (GimpAgentStream *stream,
                      JsonObject      *event)
{
  set_session (stream, get_string (event, "thread_id"));
  add_row (stream, GIMP_AGENT_ROW_INFO, _("Started"), ARGS_CHARS);
}

static void
codex_turn_completed (GimpAgentStream *stream,
                      JsonObject      *event)
{
  JsonObject *usage = get_object (event, "usage");
  gdouble     in = -1, out = -1;

  get_number (usage, "input_tokens", &in);
  get_number (usage, "output_tokens", &out);

  add_summary (stream, -1, -1, -1, in, out);
}

static void
codex_turn_failed (GimpAgentStream *stream,
                   JsonObject      *event)
{
  add_error_object (stream, get_object (event, "error"),
                    _("The run failed"));
}

static void
codex_error (GimpAgentStream *stream,
             JsonObject      *event)
{
  add_error_object (stream, event, _("Error"));
}

static gchar *
codex_tool_name (JsonObject *item)
{
  const gchar *server = get_string (item, "server");
  const gchar *tool   = get_string (item, "tool");

  if (server && tool)
    return g_strdup_printf ("%s.%s", server, tool);

  return g_strdup (tool ? tool : _("tool"));
}

static void
codex_item (GimpAgentStream *stream,
            JsonObject      *event,
            gboolean         started)
{
  JsonObject  *item = get_object (event, "item");
  const gchar *type = get_string (item, "type");

  if (! item || ! type)
    return;

  if (! strcmp (type, "agent_message"))
    {
      if (! started)
        add_text (stream, get_string (item, "text"), FALSE);
    }
  else if (! strcmp (type, "mcp_tool_call"))
    {
      gchar *name = codex_tool_name (item);

      if (started)
        {
          add_tool_call (stream, name,
                         json_object_get_member (item, "arguments"));
        }
      else
        {
          JsonObject *error  = get_object (item, "error");
          JsonObject *result = get_object (item, "result");
          gchar      *text;

          if (error || ! g_strcmp0 (get_string (item, "status"), "failed"))
            text = error ? member_text (error, "message") : NULL;
          else
            text = content_text (result ?
                                 json_object_get_member (result, "content") :
                                 NULL);

          add_tool_result (stream, name, text,
                           error != NULL ||
                           ! g_strcmp0 (get_string (item, "status"), "failed"));
          g_free (text);
        }

      g_free (name);
    }
  else if (! strcmp (type, "command_execution"))
    {
      if (started)
        {
          add_tool_call (stream, _("shell"),
                         json_object_get_member (item, "command"));
        }
      else
        {
          gdouble  code = 0;
          gchar   *out  = member_text (item, "aggregated_output");

          get_number (item, "exit_code", &code);
          add_tool_result (stream, _("shell"), out, code != 0);
          g_free (out);
        }
    }
  else if (! strcmp (type, "file_change"))
    {
      if (! started)
        {
          gchar *changes = member_text (item, "changes");

          add_tool_result (stream, _("file change"), changes,
                           ! g_strcmp0 (get_string (item, "status"),
                                        "failed"));
          g_free (changes);
        }
    }
  else if (! strcmp (type, "web_search"))
    {
      if (started)
        add_tool_call (stream, _("web search"),
                       json_object_get_member (item, "query"));
    }
  else if (! strcmp (type, "error"))
    {
      if (! started)
        add_error_object (stream, item, _("Error"));
    }
  /* reasoning, todo_list and anything new: not shown. */
}

static void
codex_item_started (GimpAgentStream *stream,
                    JsonObject      *event)
{
  codex_item (stream, event, TRUE);
}

static void
codex_item_completed (GimpAgentStream *stream,
                      JsonObject      *event)
{
  codex_item (stream, event, FALSE);
}

static const EventHandler codex_handlers[] =
{
  { "thread.started", codex_thread_started },
  { "turn.completed", codex_turn_completed },
  { "turn.failed",    codex_turn_failed    },
  { "error",          codex_error          },
  { "item.started",   codex_item_started   },
  { "item.completed", codex_item_completed },
  { NULL,             NULL                 }
};


/*  Grok Build: grok --output-format streaming-json --single <prompt>
 *  Lines: {"type": "text", "data"}, {"type": "tool_call", "toolCallId",
 *  "toolName", "rawInput"}, {"type": "tool_call_update", "toolCallId",
 *  "status", "rawOutput"}, {"type": "error", "message"},
 *  {"type": "end", "stopReason", "sessionId", "num_turns", "usage"}.
 */

static void
grok_text (GimpAgentStream *stream,
           JsonObject      *event)
{
  /* Text comes in pieces of one message. */
  add_text (stream, get_string (event, "data"), TRUE);
}

static void
grok_tool_call (GimpAgentStream *stream,
                JsonObject      *event)
{
  remember_tool (stream, get_string (event, "toolCallId"),
                 get_string (event, "toolName"));
  add_tool_call (stream, get_string (event, "toolName"),
                 json_object_get_member (event, "rawInput"));
}

static void
grok_tool_call_update (GimpAgentStream *stream,
                       JsonObject      *event)
{
  const gchar *status = get_string (event, "status");
  gchar       *text;

  if (g_strcmp0 (status, "completed") && g_strcmp0 (status, "failed"))
    return;

  text = member_text (event, "rawOutput");
  if (! text)
    text = content_text (json_object_get_member (event, "content"));

  add_tool_result (stream,
                   tool_name (stream, get_string (event, "toolCallId")),
                   text, ! g_strcmp0 (status, "failed"));
  g_free (text);
}

static void
grok_error (GimpAgentStream *stream,
            JsonObject      *event)
{
  add_error_object (stream, event, _("Error"));
}

static void
grok_end (GimpAgentStream *stream,
          JsonObject      *event)
{
  JsonObject *usage = get_object (event, "usage");
  gdouble     turns = -1, in = -1, out = -1;

  set_session (stream, get_string (event, "sessionId"));

  get_number (event, "num_turns", &turns);
  if (! get_number (usage, "input_tokens", &in))
    get_number (usage, "inputTokens", &in);
  if (! get_number (usage, "output_tokens", &out))
    get_number (usage, "outputTokens", &out);

  add_summary (stream, turns, -1, -1, in, out);
}

static const EventHandler grok_handlers[] =
{
  { "text",             grok_text             },
  { "tool_call",        grok_tool_call        },
  { "tool_call_update", grok_tool_call_update },
  { "error",            grok_error            },
  { "end",              grok_end              },
  { NULL,               NULL                  }
};


/*  Gemini CLI: gemini --output-format stream-json --prompt=<prompt>
 *  Lines: {"type": "init", "session_id", "model"}, {"type": "message",
 *  "role", "content", "delta"}, {"type": "tool_use", "tool_name",
 *  "tool_id", "parameters"}, {"type": "tool_result", "tool_id",
 *  "status", "output", "error"}, {"type": "error", "severity",
 *  "message"}, {"type": "result", "status", "error", "stats"}.
 */

static void
gemini_init (GimpAgentStream *stream,
             JsonObject      *event)
{
  add_started (stream, event);
}

static void
gemini_message (GimpAgentStream *stream,
                JsonObject      *event)
{
  if (g_strcmp0 (get_string (event, "role"), "assistant"))
    return;

  add_text (stream, get_string (event, "content"),
            get_bool (event, "delta"));
}

static void
gemini_tool_use (GimpAgentStream *stream,
                 JsonObject      *event)
{
  remember_tool (stream, get_string (event, "tool_id"),
                 get_string (event, "tool_name"));
  add_tool_call (stream, get_string (event, "tool_name"),
                 json_object_get_member (event, "parameters"));
}

static void
gemini_tool_result (GimpAgentStream *stream,
                    JsonObject      *event)
{
  gboolean  failed = ! g_strcmp0 (get_string (event, "status"), "error");
  gchar    *text;

  if (failed && get_object (event, "error"))
    text = member_text (get_object (event, "error"), "message");
  else
    text = member_text (event, "output");

  add_tool_result (stream, tool_name (stream, get_string (event, "tool_id")),
                   text, failed);
  g_free (text);
}

static void
gemini_error (GimpAgentStream *stream,
              JsonObject      *event)
{
  if (! g_strcmp0 (get_string (event, "severity"), "warning"))
    {
      gchar *text = g_strdup_printf (_("Warning: %s"),
                                     get_string (event, "message") ?
                                     get_string (event, "message") : "");

      add_row (stream, GIMP_AGENT_ROW_INFO, text, ERROR_CHARS);
      g_free (text);
    }
  else
    {
      add_error_object (stream, event, _("Error"));
    }
}

static void
gemini_result (GimpAgentStream *stream,
               JsonObject      *event)
{
  JsonObject *stats = get_object (event, "stats");
  gdouble     ms = -1, in = -1, out = -1, calls = -1;

  if (! g_strcmp0 (get_string (event, "status"), "error"))
    add_error_object (stream, get_object (event, "error"),
                      _("The run failed"));

  get_number (stats, "duration_ms", &ms);
  get_number (stats, "input_tokens", &in);
  get_number (stats, "output_tokens", &out);
  get_number (stats, "tool_calls", &calls);

  add_summary (stream, -1, -1, ms >= 0 ? ms / 1000.0 : -1, in, out);
}

static const EventHandler gemini_handlers[] =
{
  { "init",        gemini_init        },
  { "message",     gemini_message     },
  { "tool_use",    gemini_tool_use    },
  { "tool_result", gemini_tool_result },
  { "error",       gemini_error       },
  { "result",      gemini_result      },
  { NULL,          NULL               }
};


/*  Backends  */

typedef enum
{
  PROMPT_AFTER_DASHES,   /* …, "--", prompt             */
  PROMPT_LONG_OPTION,    /* …, "--option=" prompt       */
  PROMPT_OPTION_ARG      /* …, "--option", prompt;
                          * "--option=" prompt if it starts with "-"  */
} PromptForm;

typedef struct
{
  const gchar        *id;
  const gchar        *name;
  GimpAgentClient     client;
  gboolean            supported;
  const gchar        *args[8];       /* after the program            */
  PromptForm          prompt_form;
  const gchar        *prompt_option; /* without "="                  */
  const gchar        *resume_option; /* NULL: cannot resume          */
  const EventHandler *handlers;
  /* Direct providers only. */
  const gchar        *provider;      /* the helper's provider ID     */
  const gchar        *default_model;
  gboolean            needs_key;
  gboolean            has_base_url;
} BackendInfo;

/* The gaimp-assistant helper (plug-ins/gaimp-mcp/gaimp-assistant.in)
 * prints Claude Code's stream-json events, so its output is parsed with
 * claude_handlers.  It keeps the conversation itself (by session ID),
 * so every direct provider can resume.  The default models must match
 * the helper's (plug-ins/gaimp-mcp/tests/test_assistant.py checks).
 */
#define DIRECT(id, name, provider, model, key, base)                      \
  { id, name, GIMP_AGENT_N_CLIENTS, TRUE, { NULL }, PROMPT_AFTER_DASHES,  \
    NULL, "", claude_handlers, provider, model, key, base }

/* Sources for the flags and the event formats: see
 * devel-docs/agents/assistant.md.
 */
static const BackendInfo backends[GIMP_AGENT_N_BACKENDS] =
{
  [GIMP_AGENT_BACKEND_CLAUDE_CODE] =
  {
    "claude-code", N_("Claude Code"), GIMP_AGENT_CLIENT_CLAUDE_CODE, TRUE,
    /* Only GAIMP's own tools run without asking (a headless run cannot
     * ask, so anything else is refused).
     */
    { "-p", "--output-format", "stream-json", "--verbose",
      "--allowedTools", "mcp__" GIMP_AGENT_CONNECT_SERVER_NAME, NULL },
    PROMPT_AFTER_DASHES, NULL, "--resume", claude_handlers
  },
  [GIMP_AGENT_BACKEND_CODEX] =
  {
    "codex", N_("Codex"), GIMP_AGENT_CLIENT_CODEX, TRUE,
    /* The scratch folder GAIMP runs it in is not a Git repository. */
    { "exec", "--json", "--skip-git-repo-check", NULL },
    PROMPT_AFTER_DASHES, NULL, NULL, codex_handlers
  },
  [GIMP_AGENT_BACKEND_GROK_BUILD] =
  {
    "grok-build", N_("Grok Build"), GIMP_AGENT_CLIENT_GROK_BUILD, TRUE,
    { "--output-format", "streaming-json", NULL },
    PROMPT_OPTION_ARG, "--single", NULL, grok_handlers
  },
  [GIMP_AGENT_BACKEND_GEMINI_CLI] =
  {
    "gemini-cli", N_("Gemini CLI"), GIMP_AGENT_CLIENT_GEMINI_CLI, TRUE,
    { "--output-format", "stream-json", NULL },
    PROMPT_LONG_OPTION, "--prompt", NULL, gemini_handlers
  },

  [GIMP_AGENT_BACKEND_ANTHROPIC] =
    DIRECT ("anthropic", N_("Anthropic API"),
            "anthropic", "claude-sonnet-5-6", TRUE, FALSE),
  [GIMP_AGENT_BACKEND_OPENAI] =
    DIRECT ("openai", N_("OpenAI API"),
            "openai", "gpt-6.3-astra", TRUE, FALSE),
  [GIMP_AGENT_BACKEND_XAI] =
    DIRECT ("xai", N_("xAI API"),
            "xai", "grok-4.7", TRUE, FALSE),
  [GIMP_AGENT_BACKEND_GEMINI] =
    DIRECT ("gemini", N_("Google Gemini API"),
            "gemini", "gemini-3.8-flash", TRUE, FALSE),
  [GIMP_AGENT_BACKEND_OPENAI_COMPATIBLE] =
    DIRECT ("openai-compatible", N_("OpenAI-compatible server"),
            "openai-compatible", NULL, FALSE, TRUE)
};

const gchar *
gimp_agent_backend_name (GimpAgentBackend backend)
{
  g_return_val_if_fail (backend < GIMP_AGENT_N_BACKENDS, NULL);

  return gettext (backends[backend].name);
}

const gchar *
gimp_agent_backend_id (GimpAgentBackend backend)
{
  g_return_val_if_fail (backend < GIMP_AGENT_N_BACKENDS, NULL);

  return backends[backend].id;
}

GimpAgentClient
gimp_agent_backend_client (GimpAgentBackend backend)
{
  g_return_val_if_fail (backend < GIMP_AGENT_N_BACKENDS, 0);

  return backends[backend].client;
}

gboolean
gimp_agent_backend_supported (GimpAgentBackend backend)
{
  g_return_val_if_fail (backend < GIMP_AGENT_N_BACKENDS, FALSE);

  return backends[backend].supported;
}

gboolean
gimp_agent_backend_can_resume (GimpAgentBackend backend)
{
  g_return_val_if_fail (backend < GIMP_AGENT_N_BACKENDS, FALSE);

  return backends[backend].resume_option != NULL;
}

gboolean
gimp_agent_backend_is_direct (GimpAgentBackend backend)
{
  g_return_val_if_fail (backend < GIMP_AGENT_N_BACKENDS, FALSE);

  return backends[backend].provider != NULL;
}

const gchar *
gimp_agent_backend_provider (GimpAgentBackend backend)
{
  g_return_val_if_fail (backend < GIMP_AGENT_N_BACKENDS, NULL);

  return backends[backend].provider;
}

const gchar *
gimp_agent_backend_default_model (GimpAgentBackend backend)
{
  g_return_val_if_fail (backend < GIMP_AGENT_N_BACKENDS, NULL);

  return backends[backend].default_model;
}

gboolean
gimp_agent_backend_needs_key (GimpAgentBackend backend)
{
  g_return_val_if_fail (backend < GIMP_AGENT_N_BACKENDS, FALSE);

  return backends[backend].needs_key;
}

gboolean
gimp_agent_backend_has_base_url (GimpAgentBackend backend)
{
  g_return_val_if_fail (backend < GIMP_AGENT_N_BACKENDS, FALSE);

  return backends[backend].has_base_url;
}

GimpAgentBackend
gimp_agent_backend_from_provider (const gchar *provider)
{
  gint i;

  if (! provider)
    return GIMP_AGENT_N_BACKENDS;

  for (i = 0; i < GIMP_AGENT_N_BACKENDS; i++)
    if (backends[i].provider && ! strcmp (backends[i].provider, provider))
      return i;

  return GIMP_AGENT_N_BACKENDS;
}

/* Settings shared by every mode: provider, model, base URL, vision. */
static void
add_provider_settings (JsonBuilder                     *builder,
                       GimpAgentBackend                 backend,
                       const gchar                     *config_dir,
                       const GimpAgentProviderSettings *settings)
{
  json_builder_set_member_name (builder, "provider");
  json_builder_add_string_value (builder, backends[backend].provider);

  if (config_dir)
    {
      json_builder_set_member_name (builder, "config_dir");
      json_builder_add_string_value (builder, config_dir);
    }

  if (settings && settings->model && *settings->model)
    {
      json_builder_set_member_name (builder, "model");
      json_builder_add_string_value (builder, settings->model);
    }

  if (settings && backends[backend].has_base_url)
    {
      if (settings->base_url && *settings->base_url)
        {
          json_builder_set_member_name (builder, "base_url");
          json_builder_add_string_value (builder, settings->base_url);
        }

      json_builder_set_member_name (builder, "vision");
      json_builder_add_boolean_value (builder, settings->vision);
    }
}

static gchar *
builder_line (JsonBuilder *builder)
{
  JsonGenerator *generator = json_generator_new ();
  JsonNode      *root      = json_builder_get_root (builder);
  gchar         *text;
  gchar         *line;

  json_generator_set_root (generator, root);
  text = json_generator_to_data (generator, NULL);

  /* One line: json-glib escapes newlines inside strings. */
  line = g_strconcat (text, "\n", NULL);

  /* The text may hold a key (set-key). */
  gimp_agent_secret_free (text);
  json_node_unref (root);
  g_object_unref (generator);

  return line;
}

gchar *
gimp_agent_backend_request (GimpAgentBackend                 backend,
                            const gchar                     *config_dir,
                            const GimpAgentProviderSettings *settings,
                            const gchar                     *prompt,
                            const gchar                     *session_id,
                            gint                             image_id,
                            gint                             layer_id,
                            gboolean                         snapshot)
{
  JsonBuilder *builder;
  gchar       *valid;
  gchar       *line;

  g_return_val_if_fail (gimp_agent_backend_is_direct (backend), NULL);
  g_return_val_if_fail (prompt != NULL, NULL);

  builder = json_builder_new ();
  json_builder_begin_object (builder);

  json_builder_set_member_name (builder, "mode");
  json_builder_add_string_value (builder, "run");

  add_provider_settings (builder, backend, config_dir, settings);

  if (gimp_agent_session_id_valid (session_id))
    {
      json_builder_set_member_name (builder, "session_id");
      json_builder_add_string_value (builder, session_id);
    }

  if (image_id > 0)
    {
      json_builder_set_member_name (builder, "image_id");
      json_builder_add_int_value (builder, image_id);

      if (layer_id > 0)
        {
          json_builder_set_member_name (builder, "layer_id");
          json_builder_add_int_value (builder, layer_id);
        }

      json_builder_set_member_name (builder, "snapshot");
      json_builder_add_boolean_value (builder, snapshot);
    }

  valid = g_utf8_make_valid (prompt, -1);
  if (g_utf8_strlen (valid, -1) > GIMP_AGENT_ASSISTANT_MAX_PROMPT)
    *g_utf8_offset_to_pointer (valid, GIMP_AGENT_ASSISTANT_MAX_PROMPT) = '\0';

  json_builder_set_member_name (builder, "prompt");
  json_builder_add_string_value (builder, valid);
  g_free (valid);

  json_builder_end_object (builder);

  line = builder_line (builder);
  g_object_unref (builder);

  return line;
}

gchar *
gimp_agent_provider_request (GimpAgentProviderMode            mode,
                             GimpAgentBackend                 backend,
                             const gchar                     *config_dir,
                             const GimpAgentProviderSettings *settings,
                             const gchar                     *key)
{
  static const gchar *modes[] = { "has-key", "set-key", "clear-key", "test" };
  JsonBuilder        *builder;
  gchar              *line;
  gint                i;

  g_return_val_if_fail (mode <= GIMP_AGENT_PROVIDER_TEST, NULL);
  g_return_val_if_fail (mode == GIMP_AGENT_PROVIDER_HAS_KEY ||
                        gimp_agent_backend_is_direct (backend), NULL);
  g_return_val_if_fail (mode != GIMP_AGENT_PROVIDER_SET_KEY || key, NULL);

  builder = json_builder_new ();
  json_builder_begin_object (builder);

  json_builder_set_member_name (builder, "mode");
  json_builder_add_string_value (builder, modes[mode]);

  if (mode == GIMP_AGENT_PROVIDER_HAS_KEY)
    {
      if (config_dir)
        {
          json_builder_set_member_name (builder, "config_dir");
          json_builder_add_string_value (builder, config_dir);
        }

      json_builder_set_member_name (builder, "providers");
      json_builder_begin_array (builder);
      for (i = 0; i < GIMP_AGENT_N_BACKENDS; i++)
        if (backends[i].provider)
          json_builder_add_string_value (builder, backends[i].provider);
      json_builder_end_array (builder);
    }
  else
    {
      add_provider_settings (builder, backend, config_dir, settings);
    }

  if (mode == GIMP_AGENT_PROVIDER_SET_KEY)
    {
      json_builder_set_member_name (builder, "key");
      json_builder_add_string_value (builder, key);
    }

  json_builder_end_object (builder);

  line = builder_line (builder);

  /* The builder's copy of the key goes with it; json-glib does not
   * wipe it (a limit of doing this in-process at all).
   */
  g_object_unref (builder);

  return line;
}

gboolean
gimp_agent_api_key_valid (const gchar *key)
{
  const gchar *c;
  gsize        len;

  if (! key)
    return FALSE;

  len = strlen (key);
  if (len < 8 || len > GIMP_AGENT_API_KEY_MAX)
    return FALSE;

  /* Same rule as the helper: printable ASCII without spaces, quotes or
   * backslashes.  Every provider's keys fit, and the key then has one
   * spelling everywhere, raw or JSON-escaped.
   */
  for (c = key; *c; c++)
    if (*c < 0x21 || *c > 0x7e || *c == '"' || *c == '\\')
      return FALSE;

  return TRUE;
}

void
gimp_agent_secret_free (gchar *secret)
{
  if (! secret)
    return;

  /* volatile, so the compiler keeps the stores before free(). */
  {
    volatile gchar *p = secret;

    while (*p)
      *p++ = '\0';
  }

  g_free (secret);
}

GimpAgentProviderReply *
gimp_agent_provider_reply_parse (const gchar *output,
                                 gsize        len)
{
  GimpAgentProviderReply  *reply = g_slice_new0 (GimpAgentProviderReply);
  gchar                  **lines;
  gchar                   *text;
  gint                     i;

  for (i = 0; i < GIMP_AGENT_N_BACKENDS; i++)
    reply->key_set[i] = -1;

  if (! output)
    return reply;

  text  = g_strndup (output, MIN (len, 4 * GIMP_AGENT_ASSISTANT_MAX_LINE));
  lines = g_strsplit (text, "\n", 256);

  for (i = 0; lines[i]; i++)
    {
      JsonParser  *parser;
      JsonNode    *root;
      JsonObject  *event;
      const gchar *type;
      gsize        n = strlen (lines[i]);

      if (! n || ! gimp_agent_json_check (lines[i], n, NULL))
        continue;

      parser = json_parser_new ();

      if (json_parser_load_from_data (parser, lines[i], n, NULL) &&
          (root = json_parser_get_root (parser)) &&
          JSON_NODE_HOLDS_OBJECT (root))
        {
          event = json_node_get_object (root);
          type  = get_string (event, "type");

          if (! g_strcmp0 (type, "key"))
            {
              GimpAgentBackend b;

              b = gimp_agent_backend_from_provider (get_string (event,
                                                                "provider"));
              if (b < GIMP_AGENT_N_BACKENDS)
                {
                  JsonNode *set = json_object_get_member (event, "set");

                  if (set && JSON_NODE_HOLDS_VALUE (set) &&
                      json_node_get_value_type (set) == G_TYPE_BOOLEAN)
                    reply->key_set[b] = json_node_get_boolean (set) ? 1 : 0;
                }
            }
          else if (! g_strcmp0 (type, "test") || ! g_strcmp0 (type, "error"))
            {
              const gchar *message = get_string (event, "message");
              JsonNode    *ok      = json_object_get_member (event, "ok");

              if (! strcmp (type, "test"))
                {
                  reply->have_test = TRUE;
                  reply->test_ok   = (ok && JSON_NODE_HOLDS_VALUE (ok) &&
                                      json_node_get_value_type (ok) ==
                                      G_TYPE_BOOLEAN &&
                                      json_node_get_boolean (ok));
                }
              else
                {
                  reply->error = TRUE;
                }

              g_free (reply->message);
              reply->message = gimp_agent_display_text (message ? message :
                                                        type, ERROR_CHARS);
            }
        }

      g_object_unref (parser);
    }

  g_strfreev (lines);
  g_free (text);

  return reply;
}

void
gimp_agent_provider_reply_free (GimpAgentProviderReply *reply)
{
  if (! reply)
    return;

  g_free (reply->message);
  g_slice_free (GimpAgentProviderReply, reply);
}

gboolean
gimp_agent_session_id_valid (const gchar *session_id)
{
  const gchar *p;

  if (! session_id || ! *session_id || *session_id == '-' ||
      strlen (session_id) > SESSION_ID_MAX)
    return FALSE;

  for (p = session_id; *p; p++)
    if (! g_ascii_isalnum (*p) && *p != '-' && *p != '_' && *p != '.')
      return FALSE;

  return TRUE;
}

gchar **
gimp_agent_backend_argv (GimpAgentBackend  backend,
                         const gchar      *program,
                         const gchar      *prompt,
                         const gchar      *session_id)
{
  const BackendInfo *info;
  GPtrArray         *argv;
  gint               i;

  g_return_val_if_fail (backend < GIMP_AGENT_N_BACKENDS, NULL);
  g_return_val_if_fail (program != NULL, NULL);
  g_return_val_if_fail (prompt != NULL, NULL);

  info = &backends[backend];
  argv = g_ptr_array_new ();

  g_ptr_array_add (argv, g_strdup (program));

  /* The helper reads its request, prompt included, on stdin
   * (gimp_agent_backend_request()).
   */
  if (info->provider)
    {
      g_ptr_array_add (argv, NULL);

      return (gchar **) g_ptr_array_free (argv, FALSE);
    }

  for (i = 0; info->args[i]; i++)
    g_ptr_array_add (argv, g_strdup (info->args[i]));

  if (info->resume_option && gimp_agent_session_id_valid (session_id))
    {
      g_ptr_array_add (argv, g_strdup (info->resume_option));
      g_ptr_array_add (argv, g_strdup (session_id));
    }

  switch (info->prompt_form)
    {
    case PROMPT_AFTER_DASHES:
      /* Everything after "--" is an operand, never an option. */
      g_ptr_array_add (argv, g_strdup ("--"));
      g_ptr_array_add (argv, g_strdup (prompt));
      break;

    case PROMPT_LONG_OPTION:
      /* The value of "--option=…" is taken as it is, even if it
       * starts with "-".
       */
      g_ptr_array_add (argv, g_strconcat (info->prompt_option, "=",
                                          prompt, NULL));
      break;

    case PROMPT_OPTION_ARG:
      /* The documented form.  A value that starts with "-" could be
       * read as an option, so that one goes in "--option=…" instead.
       * GAIMP's prompts start with "[GAIMP context", so it never does
       * in practice.
       */
      if (prompt[0] == '-')
        {
          g_ptr_array_add (argv, g_strconcat (info->prompt_option, "=",
                                              prompt, NULL));
        }
      else
        {
          g_ptr_array_add (argv, g_strdup (info->prompt_option));
          g_ptr_array_add (argv, g_strdup (prompt));
        }
      break;
    }

  g_ptr_array_add (argv, NULL);

  return (gchar **) g_ptr_array_free (argv, FALSE);
}

gchar *
gimp_agent_assistant_context (gint         image_id,
                              const gchar *image_name,
                              gint         width,
                              gint         height,
                              const gint  *layer_ids,
                              gint         n_layer_ids)
{
  GString *out;
  gchar   *name;
  gint     i;

  if (image_id <= 0)
    return g_strdup ("[GAIMP context: no image is open]");

  /* One line, whatever the image is called. */
  name = gimp_agent_display_text (image_name ? image_name : "", 200);
  out  = g_string_new (NULL);

  g_string_append_printf (out,
                          "[GAIMP context: active image ID %d \"%s\", "
                          "%dx%d px; ",
                          image_id, name, width, height);

  if (n_layer_ids > 0)
    {
      g_string_append (out, "selected layer IDs: ");

      for (i = 0; i < n_layer_ids && i < 64; i++)
        g_string_append_printf (out, "%s%d", i ? ", " : "", layer_ids[i]);

      if (n_layer_ids > 64)
        g_string_append (out, ", …");
    }
  else
    {
      g_string_append (out, "no layer selected");
    }

  g_string_append (out, "]");
  g_free (name);

  return g_string_free (out, FALSE);
}

gchar *
gimp_agent_assistant_about (gint         image_id,
                            const gchar *image_name,
                            gint         layer_id,
                            const gchar *layer_name)
{
  gchar *image = gimp_agent_display_text (image_name ? image_name : "", 200);
  gchar *text;

  if (layer_id > 0)
    {
      gchar *layer = gimp_agent_display_text (layer_name ? layer_name : "",
                                              200);

      text = g_strdup_printf ("About layer \"%s\" (ID %d) in image \"%s\" "
                              "(ID %d): ",
                              layer, layer_id, image, image_id);
      g_free (layer);
    }
  else
    {
      text = g_strdup_printf ("About image \"%s\" (ID %d): ",
                              image, image_id);
    }

  g_free (image);

  return text;
}

glong
gimp_agent_assistant_about_len (const gchar *text,
                                const gchar *prefix)
{
  if (! text || ! prefix || ! *prefix)
    return 0;

  if (! g_str_has_prefix (text, prefix))
    return 0;

  return g_utf8_strlen (prefix, -1);
}

gchar *
gimp_agent_assistant_prompt (const gchar *context,
                             const gchar *text)
{
  gchar *valid;
  gchar *prompt;

  valid = g_utf8_make_valid (text ? text : "", -1);

  if (g_utf8_strlen (valid, -1) > GIMP_AGENT_ASSISTANT_MAX_PROMPT)
    *g_utf8_offset_to_pointer (valid, GIMP_AGENT_ASSISTANT_MAX_PROMPT) = '\0';

  /* NUL cannot be passed in argv anyway; the context line comes first,
   * so the prompt never starts with "-".
   */
  prompt = g_strconcat (context ? context : "", context ? "\n\n" : "",
                        valid, NULL);
  g_free (valid);

  return prompt;
}


/*  The stream  */

GimpAgentStream *
gimp_agent_stream_new (GimpAgentBackend backend,
                       gsize            max_line)
{
  GimpAgentStream *stream;

  g_return_val_if_fail (backend < GIMP_AGENT_N_BACKENDS, NULL);

  stream           = g_slice_new0 (GimpAgentStream);
  stream->backend  = backend;
  stream->max_line = max_line > 0 ? max_line : GIMP_AGENT_ASSISTANT_MAX_LINE;
  stream->line     = g_string_new (NULL);
  stream->rows     = g_ptr_array_new_with_free_func ((GDestroyNotify) row_free);
  stream->tools    = g_hash_table_new_full (g_str_hash, g_str_equal,
                                            g_free, g_free);

  return stream;
}

void
gimp_agent_stream_free (GimpAgentStream *stream)
{
  if (! stream)
    return;

  g_string_free (stream->line, TRUE);
  g_ptr_array_unref (stream->rows);
  g_hash_table_unref (stream->tools);
  g_free (stream->session_id);

  g_slice_free (GimpAgentStream, stream);
}

static void
add_unparsed (GimpAgentStream *stream,
              const gchar     *line,
              gsize            len,
              gsize            total)
{
  gchar *head;
  gchar *shown;
  gchar *text;

  head  = g_strndup (line, MIN (len, UNPARSED_CHARS * 4));
  shown = gimp_agent_display_text (head, UNPARSED_CHARS);

  if (total > len)
    text = g_strdup_printf (_("Unparsed output (%" G_GSIZE_FORMAT
                              " bytes): %s"), total, shown);
  else
    text = g_strdup_printf (_("Unparsed output: %s"), shown);

  add_row_take (stream, GIMP_AGENT_ROW_UNPARSED,
                gimp_agent_display_text (text, UNPARSED_CHARS + 60), FALSE);

  g_free (text);
  g_free (shown);
  g_free (head);
}

static void
parse_line (GimpAgentStream *stream,
            const gchar     *line,
            gsize            len)
{
  const EventHandler *handlers = backends[stream->backend].handlers;
  JsonParser         *parser;
  JsonNode           *root;
  JsonObject         *event;
  const gchar        *type;
  gint                i;

  /* Blank lines (and a CR from CRLF) are nothing. */
  while (len && (line[len - 1] == '\r' || line[len - 1] == ' ' ||
                 line[len - 1] == '\t'))
    len--;
  if (! len)
    return;

  if (memchr (line, '\0', len) ||
      ! gimp_agent_json_check (line, len, NULL))
    {
      add_unparsed (stream, line, len, len);
      return;
    }

  parser = json_parser_new ();

  if (! json_parser_load_from_data (parser, line, len, NULL) ||
      ! (root = json_parser_get_root (parser)) ||
      ! JSON_NODE_HOLDS_OBJECT (root))
    {
      add_unparsed (stream, line, len, len);
      g_object_unref (parser);
      return;
    }

  event = json_node_get_object (root);
  type  = get_string (event, "type");

  for (i = 0; type && handlers[i].type; i++)
    {
      if (! strcmp (handlers[i].type, type))
        {
          handlers[i].func (stream, event);
          break;
        }
    }

  /* Generic fallback: an event this table does not know is not shown,
   * unless it says it is an error.
   */
  if (type && ! handlers[i].type && strstr (type, "error"))
    add_error_object (stream, event, type);

  g_object_unref (parser);
}

void
gimp_agent_stream_feed (GimpAgentStream *stream,
                        const gchar     *data,
                        gsize            len)
{
  g_return_if_fail (stream != NULL);
  g_return_if_fail (data != NULL || len == 0);

  while (len)
    {
      const gchar *nl   = memchr (data, '\n', len);
      gsize        part = nl ? (gsize) (nl - data) : len;

      if (stream->overlong)
        {
          stream->dropped += part;
        }
      else if (stream->line->len + part > stream->max_line)
        {
          /* Keep the start for the row, drop the rest of the line
           * (the row says how long the whole line was).
           */
          gsize room = UNPARSED_CHARS * 4;
          gsize keep = 0;

          if (stream->line->len < room)
            keep = MIN (part, room - stream->line->len);

          g_string_append_len (stream->line, data, keep);

          stream->dropped  = part - keep;
          stream->overlong = TRUE;
        }
      else
        {
          g_string_append_len (stream->line, data, part);
        }

      if (! nl)
        break;

      if (stream->overlong)
        add_unparsed (stream, stream->line->str, stream->line->len,
                      stream->line->len + stream->dropped);
      else
        parse_line (stream, stream->line->str, stream->line->len);

      g_string_truncate (stream->line, 0);
      stream->overlong = FALSE;
      stream->dropped  = 0;

      data += part + 1;
      len  -= part + 1;
    }
}

void
gimp_agent_stream_finish (GimpAgentStream *stream)
{
  g_return_if_fail (stream != NULL);

  if (stream->overlong)
    add_unparsed (stream, stream->line->str, stream->line->len,
                  stream->line->len + stream->dropped);
  else if (stream->line->len)
    parse_line (stream, stream->line->str, stream->line->len);

  g_string_truncate (stream->line, 0);
  stream->overlong = FALSE;
  stream->dropped  = 0;
}

GPtrArray *
gimp_agent_stream_take_rows (GimpAgentStream *stream)
{
  GPtrArray *rows;

  g_return_val_if_fail (stream != NULL, NULL);

  rows         = stream->rows;
  stream->rows = g_ptr_array_new_with_free_func ((GDestroyNotify) row_free);

  return rows;
}

const gchar *
gimp_agent_stream_session_id (GimpAgentStream *stream)
{
  g_return_val_if_fail (stream != NULL, NULL);

  return stream->session_id;
}
