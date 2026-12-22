/* GAIMP - AI-native image editor
 * Copyright (C) 2026 The GAIMP authors
 *
 * gimpagentassistantstream.h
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

#pragma once

/* Only GLib and json-glib, so that the parsers and the command lines
 * can be unit tested against recorded output
 * (app/tests/test-agent-assistant.c).
 *
 * The CLI reaches GAIMP through its own MCP configuration ("Connect an
 * Agent" in Preferences); nothing here ever sees the bridge's token.
 */

/* A longer line is not parsed (shown as one "unparsed output" row). */
#define GIMP_AGENT_ASSISTANT_MAX_LINE    (1024 * 1024)
/* At most this many characters of a prompt are sent. */
#define GIMP_AGENT_ASSISTANT_MAX_PROMPT  (64 * 1024)


typedef enum
{
  GIMP_AGENT_BACKEND_CLAUDE_CODE,
  GIMP_AGENT_BACKEND_CODEX,
  GIMP_AGENT_BACKEND_GROK_BUILD,
  GIMP_AGENT_BACKEND_GEMINI_CLI,

  GIMP_AGENT_N_BACKENDS
} GimpAgentBackend;

typedef enum
{
  GIMP_AGENT_ROW_INFO,        /* session started, warnings              */
  GIMP_AGENT_ROW_TEXT,        /* what the assistant said                */
  GIMP_AGENT_ROW_TOOL_CALL,   /* tool name and (shortened) arguments    */
  GIMP_AGENT_ROW_TOOL_RESULT, /* (shortened) tool output                */
  GIMP_AGENT_ROW_ERROR,       /* a failed tool call or a failed run     */
  GIMP_AGENT_ROW_SUMMARY,     /* the end of a run: turns, cost, tokens  */
  GIMP_AGENT_ROW_UNPARSED     /* a line that was not valid JSON         */
} GimpAgentRowKind;

typedef struct
{
  GimpAgentRowKind  kind;
  gchar            *text;    /* safe to show: see gimp_agent_display_text() */
  gboolean          append;  /* continues the previous row (same kind)    */
} GimpAgentRow;

typedef struct _GimpAgentStream GimpAgentStream;


/*  Backends  */

const gchar * gimp_agent_backend_name         (GimpAgentBackend   backend);
const gchar * gimp_agent_backend_id           (GimpAgentBackend   backend);
/* The client (include gimpagentconnect.h first) whose detection and
 * "connected" state the backend uses.
 */
GimpAgentClient gimp_agent_backend_client       (GimpAgentBackend   backend);
/* FALSE if GAIMP does not know the CLI's headless JSON output well
 * enough to run it yet.
 */
gboolean      gimp_agent_backend_supported    (GimpAgentBackend   backend);
/* Whether a session ID from the stream can be passed back to continue
 * the conversation.
 */
gboolean      gimp_agent_backend_can_resume   (GimpAgentBackend   backend);

/* The argv (no shell) that runs @program headless on @prompt, with
 * @session_id continued if the backend can resume and it is valid.
 * The prompt is always one argv element that the CLI cannot read as an
 * option, whatever it starts with.
 */
gchar      ** gimp_agent_backend_argv         (GimpAgentBackend   backend,
                                               const gchar       *program,
                                               const gchar       *prompt,
                                               const gchar       *session_id);

/* A session ID that is safe to put on a command line. */
gboolean      gimp_agent_session_id_valid     (const gchar       *session_id);

/* The line put in front of the user's prompt, e.g.
 * "[GAIMP context: active image ID 1 "a.png", 100x100 px; selected
 * layer IDs: 2, 3]".  @image_id <= 0 means no image.
 */
gchar       * gimp_agent_assistant_context    (gint               image_id,
                                               const gchar       *image_name,
                                               gint               width,
                                               gint               height,
                                               const gint        *layer_ids,
                                               gint               n_layer_ids);
/* The prompt "Ask AI Assistant…" starts with: "About layer <name> (ID n)
 * in image <name> (ID m): ", or "About image <name> (ID m): " if
 * @layer_id <= 0.  The names are made safe and shortened.
 */
gchar       * gimp_agent_assistant_about      (gint               image_id,
                                               const gchar       *image_name,
                                               gint               layer_id,
                                               const gchar       *layer_name);
/* How many characters at the start of @text are an earlier "About …: "
 * prefix that "Ask AI Assistant…" put there (@prefix, the exact text it
 * inserted last time), so a new ask can replace it instead of stacking
 * a second one.  0 if @text does not start with @prefix, or @prefix is
 * NULL or empty.  The user's own text after it is never counted.
 */
glong         gimp_agent_assistant_about_len  (const gchar       *text,
                                               const gchar       *prefix);
/* @context, a blank line and @text (cut to GIMP_AGENT_ASSISTANT_MAX_PROMPT). */
gchar       * gimp_agent_assistant_prompt     (const gchar       *context,
                                               const gchar       *text);


/*  The output stream  */

GimpAgentStream * gimp_agent_stream_new        (GimpAgentBackend  backend,
                                                gsize             max_line);
void              gimp_agent_stream_free       (GimpAgentStream  *stream);

/* Feeds output as it arrives, in pieces of any size. */
void              gimp_agent_stream_feed       (GimpAgentStream  *stream,
                                                const gchar      *data,
                                                gsize             len);
/* The output ended: parses a last line without a newline. */
void              gimp_agent_stream_finish     (GimpAgentStream  *stream);

/* The rows made since the last call, oldest first (free with
 * g_ptr_array_unref()).
 */
GPtrArray       * gimp_agent_stream_take_rows  (GimpAgentStream  *stream);

/* The session ID the CLI reported, or NULL. */
const gchar     * gimp_agent_stream_session_id (GimpAgentStream  *stream);
