/* GAIMP - AI-native image editor
 * Copyright (C) 2026 The GAIMP authors
 *
 * gimpagentassistantstream.h
 * Running an agent CLI headless, or the gaimp-assistant helper for a
 * direct provider, for the AI Assistant dockable: the command line or
 * request, and the JSON-lines output turned into rows to show.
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
 * Agent" in Preferences); the gaimp-assistant helper reads the bridge's
 * token file itself.  Nothing here ever sees the bridge's token, and an
 * API key only passes through gimp_agent_provider_request(), on its way
 * to the helper's stdin and the system keyring.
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

  /* Direct providers: gaimp-assistant talks to the provider's API. */
  GIMP_AGENT_BACKEND_ANTHROPIC,
  GIMP_AGENT_BACKEND_OPENAI,
  GIMP_AGENT_BACKEND_XAI,
  GIMP_AGENT_BACKEND_GEMINI,
  GIMP_AGENT_BACKEND_OPENAI_COMPATIBLE,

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
 * "connected" state the backend uses; GIMP_AGENT_N_CLIENTS for a direct
 * provider, which uses none.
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
 * option, whatever it starts with.  For a direct provider it is just
 * @program (the helper): the prompt goes in gimp_agent_backend_request().
 */
gchar      ** gimp_agent_backend_argv         (GimpAgentBackend   backend,
                                               const gchar       *program,
                                               const gchar       *prompt,
                                               const gchar       *session_id);

/* Direct providers: run by the gaimp-assistant helper instead of a CLI. */
gboolean      gimp_agent_backend_is_direct    (GimpAgentBackend   backend);
/* The helper's provider ID ("anthropic", …), or NULL for a CLI. */
const gchar * gimp_agent_backend_provider     (GimpAgentBackend   backend);
/* The model used when none is set, or NULL (the OpenAI-compatible
 * endpoint has no default: its model must be set).
 */
const gchar * gimp_agent_backend_default_model(GimpAgentBackend   backend);
/* Whether the provider needs an API key (a local OpenAI-compatible
 * server usually does not).
 */
gboolean      gimp_agent_backend_needs_key    (GimpAgentBackend   backend);
/* Whether the base URL can be set (the OpenAI-compatible endpoint). */
gboolean      gimp_agent_backend_has_base_url (GimpAgentBackend   backend);
/* The backend of a helper provider ID, or GIMP_AGENT_N_BACKENDS. */
GimpAgentBackend gimp_agent_backend_from_provider (const gchar   *provider);

/* What a direct provider is set to (never the key). */
typedef struct
{
  const gchar *model;     /* NULL or "": the default model              */
  const gchar *base_url;  /* used for the OpenAI-compatible one only    */
  gboolean     vision;    /* OpenAI-compatible: send images             */
} GimpAgentProviderSettings;

/* The one JSON line (with its newline) that the helper reads on stdin
 * for a run of @prompt.  @image_id > 0 and @snapshot: the helper first
 * renders that image (and @layer_id if > 0) through the bridge and
 * sends it along.  @config_dir is GAIMP's configuration folder.
 */
gchar       * gimp_agent_backend_request      (GimpAgentBackend   backend,
                                               const gchar       *config_dir,
                                               const GimpAgentProviderSettings *settings,
                                               const gchar       *prompt,
                                               const gchar       *session_id,
                                               gint               image_id,
                                               gint               layer_id,
                                               gboolean           snapshot);

typedef enum
{
  GIMP_AGENT_PROVIDER_HAS_KEY,   /* which providers have a key (all)    */
  GIMP_AGENT_PROVIDER_SET_KEY,   /* store @key for @backend             */
  GIMP_AGENT_PROVIDER_CLEAR_KEY, /* remove @backend's key               */
  GIMP_AGENT_PROVIDER_TEST       /* a small request to @backend         */
} GimpAgentProviderMode;

/* The request line for one of the key or test modes.  @key is used by
 * SET_KEY only.  The result holds the key in that case: wipe it with
 * gimp_agent_secret_free().
 */
gchar       * gimp_agent_provider_request     (GimpAgentProviderMode  mode,
                                               GimpAgentBackend       backend,
                                               const gchar           *config_dir,
                                               const GimpAgentProviderSettings *settings,
                                               const gchar           *key);
/* Overwrites @secret with zeros, then frees it. */
void          gimp_agent_secret_free          (gchar             *secret);

/* Longest API key accepted (the helper checks the same). */
#define GIMP_AGENT_API_KEY_MAX 4096
/* Whether @key can be an API key: 8 to GIMP_AGENT_API_KEY_MAX printable
 * ASCII characters without spaces, quotes or backslashes.
 */
gboolean      gimp_agent_api_key_valid        (const gchar       *key);

/* What the helper answered in a key or test mode. */
typedef struct
{
  gint      key_set[GIMP_AGENT_N_BACKENDS]; /* -1 not reported, 0, 1     */
  gboolean  have_test;                      /* a "test" event was seen   */
  gboolean  test_ok;
  gchar    *message;  /* the test result or the error, safe to show,
                       * or NULL                                        */
  gboolean  error;    /* an "error" event was seen                      */
} GimpAgentProviderReply;

GimpAgentProviderReply * gimp_agent_provider_reply_parse (const gchar *output,
                                                          gsize        len);
void          gimp_agent_provider_reply_free  (GimpAgentProviderReply *reply);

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
