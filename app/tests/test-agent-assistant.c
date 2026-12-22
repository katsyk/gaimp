/* GAIMP - AI-native image editor
 * Copyright (C) 2026 The GAIMP authors
 *
 * test-agent-assistant.c
 * Unit tests for app/widgets/gimpagentassistantstream.c: the per-CLI
 * parsers of the AI Assistant's output stream (against recorded and
 * documented output), the command lines it runs, and stopping a run.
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

#include <stdlib.h>
#include <string.h>

#include <glib/gstdio.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>

#ifndef G_OS_WIN32
#include <signal.h>
#include <unistd.h>
#endif

#include "widgets/gimpagentbridge.h"
#include "widgets/gimpagentconnect.h"
#include "widgets/gimpagentassistantstream.h"


static gchar *
fixture (const gchar *name,
         gsize       *len)
{
  const gchar *dir = g_getenv ("GAIMP_ASSISTANT_FIXTURES");
  gchar       *path;
  gchar       *text  = NULL;
  GError      *error = NULL;

  g_assert_nonnull (dir);

  path = g_build_filename (dir, name, NULL);
  g_file_get_contents (path, &text, len, &error);
  g_assert_no_error (error);
  g_free (path);

  return text;
}

static const gchar *
kind_name (GimpAgentRowKind kind)
{
  switch (kind)
    {
    case GIMP_AGENT_ROW_INFO:        return "info";
    case GIMP_AGENT_ROW_TEXT:        return "text";
    case GIMP_AGENT_ROW_TOOL_CALL:   return "call";
    case GIMP_AGENT_ROW_TOOL_RESULT: return "result";
    case GIMP_AGENT_ROW_ERROR:       return "error";
    case GIMP_AGENT_ROW_SUMMARY:     return "summary";
    case GIMP_AGENT_ROW_UNPARSED:    return "unparsed";
    }

  return "?";
}

/* The rows as the dock shows them, one "kind: text" per line, with
 * appended pieces joined to the row they continue.
 */
static void
render_rows (GString   *out,
             GPtrArray *rows)
{
  guint i;

  for (i = 0; i < rows->len; i++)
    {
      GimpAgentRow *row = g_ptr_array_index (rows, i);

      /* What is shown must be valid UTF-8 without bidi controls. */
      g_assert_true (g_utf8_validate (row->text, -1, NULL));
      g_assert_null (strstr (row->text, "\342\200\256")); /* U+202E */
      g_assert_null (strstr (row->text, "\342\200\213")); /* U+200B */

      if (row->append && out->len)
        {
          g_assert_cmpint (out->str[out->len - 1], ==, '\n');
          g_string_truncate (out, out->len - 1);
        }
      else
        {
          g_string_append_printf (out, "%s: ", kind_name (row->kind));
        }

      g_string_append (out, row->text);
      g_string_append_c (out, '\n');
    }
}

/* Feeds @data in pieces of @chunk bytes (0: all at once). */
static gchar *
parse (GimpAgentBackend   backend,
       const gchar       *data,
       gsize              len,
       gsize              chunk,
       gsize              max_line,
       gchar            **session_id)
{
  GimpAgentStream *stream = gimp_agent_stream_new (backend, max_line);
  GString         *out    = g_string_new (NULL);
  GPtrArray       *rows;
  gsize            done   = 0;

  while (done < len)
    {
      gsize n = chunk ? MIN (chunk, len - done) : len;

      gimp_agent_stream_feed (stream, data + done, n);
      done += n;

      /* The dock takes rows as they come. */
      rows = gimp_agent_stream_take_rows (stream);
      render_rows (out, rows);
      g_ptr_array_unref (rows);
    }

  gimp_agent_stream_finish (stream);
  rows = gimp_agent_stream_take_rows (stream);
  render_rows (out, rows);
  g_ptr_array_unref (rows);

  if (session_id)
    *session_id = g_strdup (gimp_agent_stream_session_id (stream));

  gimp_agent_stream_free (stream);

  return g_string_free (out, FALSE);
}

static gchar *
parse_text (GimpAgentBackend  backend,
            const gchar      *text)
{
  return parse (backend, text, strlen (text), 0, 0, NULL);
}

/* The same rows whichever way the output is cut into pieces. */
/* The rows expected from "<name>.jsonl" are in "<name>.rows". */
static void
check_fixture (GimpAgentBackend  backend,
               const gchar      *name,
               const gchar      *expected_session)
{
  static const gsize  chunks[] = { 1, 2, 3, 7, 64, 4096 };
  gchar              *file;
  gsize               len;
  gchar              *data;
  gchar              *expected;
  gchar              *session = NULL;
  gchar              *rows;
  guint               i;

  file = g_strconcat (name, ".jsonl", NULL);
  data = fixture (file, &len);
  g_free (file);

  rows = parse (backend, data, len, 0, 0, &session);
  file = g_strconcat (name, ".rows", NULL);
  expected = fixture (file, NULL);
  g_free (file);
  g_assert_cmpstr (rows, ==, expected);
  g_assert_cmpstr (session, ==, expected_session);
  g_free (session);
  g_free (rows);

  for (i = 0; i < G_N_ELEMENTS (chunks); i++)
    {
      rows = parse (backend, data, len, chunks[i], 0, NULL);
      g_assert_cmpstr (rows, ==, expected);
      g_free (rows);
    }

  /* Without the last newline, the last line still counts. */
  if (len && data[len - 1] == '\n')
    {
      rows = parse (backend, data, len - 1, 5, 0, NULL);
      g_assert_cmpstr (rows, ==, expected);
      g_free (rows);
    }

  g_free (expected);
  g_free (data);
}


/*  The parsers  */

/* A real Claude Code run (made with "claude -p --output-format
 * stream-json --verbose" against GAIMP, with paths, IDs and signatures
 * scrubbed).
 */
static void
test_claude_code (void)
{
  check_fixture (GIMP_AGENT_BACKEND_CLAUDE_CODE, "claude-code",
                 "821c7e4d-2bab-4711-b2af-9bd6796eb14c");
}

/* Codex's "exec --json" events, written from its documentation and
 * source (exec_events.rs).
 */
static void
test_codex (void)
{
  check_fixture (GIMP_AGENT_BACKEND_CODEX, "codex",
                 "0199a213-81c0-7800-8aa1-bbab2a035a53");
}

/* Grok Build's "--output-format streaming-json", from its headless
 * mode documentation.  Text comes in pieces.
 */
static void
test_grok_build (void)
{
  check_fixture (GIMP_AGENT_BACKEND_GROK_BUILD, "grok-build",
                 "5f0c1d2e-3a4b-4c5d-8e6f-7a8b9c0d1e2f");
}

/* Gemini CLI's "--output-format stream-json", from its documentation
 * and source (output/types.ts).
 */
static void
test_gemini_cli (void)
{
  check_fixture (GIMP_AGENT_BACKEND_GEMINI_CLI, "gemini-cli",
                 "c6b5d1a0-7d2e-4a3b-9c8d-1e2f3a4b5c6d");
}

/* Lines that are not what the parser expects are shown as one row each
 * and never stop the rest of the stream from being read.
 */
static void
test_bad_lines (void)
{
  static const gchar text[] =
    "\n"
    "   \r\n"
    "not json at all\n"
    "{\"type\": \"assistant\", \"message\": \n"   /* cut short          */
    "[1, 2, 3]\n"                               /* not an object      */
    "\"just a string\"\n"
    "{\"type\": \"assistant\", \"message\": {\"content\": "
    "[{\"type\": \"text\", \"text\": \"still here\"}]}}\r\n"
    "{\"type\": \"assistant\", \"message\": {\"content\": "
    "[{\"type\": \"tool_use\", \"id\": 5, \"name\": [1]}]}}\n"
    "{\"type\": \"user\", \"message\": {\"content\": \"x\"}}\n"
    "{\"type\": 7}\n"
    "{\"type\": \"brand_new_event\", \"x\": 1}\n"
    "{\"type\": \"rate_error\", \"message\": \"slow down\"}\n"
    "{\"a\": 1, \"a\": 2}\n"                     /* duplicate member   */
    "{\"type\": \"result\", \"subtype\": \"error_max_turns\", "
    "\"is_error\": true, \"num_turns\": 2}\n"
    "{\"type\": \"assistant\"";                 /* no newline at end  */
  gchar *rows = parse_text (GIMP_AGENT_BACKEND_CLAUDE_CODE, text);

  g_assert_cmpstr (rows, ==,
                   "unparsed: Unparsed output: not json at all\n"
                   "unparsed: Unparsed output: {\"type\": \"assistant\", "
                   "\"message\":\n"
                   "unparsed: Unparsed output: [1, 2, 3]\n"
                   "unparsed: Unparsed output: \"just a string\"\n"
                   "text: still here\n"
                   "call: tool\n"
                   "error: slow down\n"
                   "unparsed: Unparsed output: {\"a\": 1, \"a\": 2}\n"
                   "error: The run failed (error_max_turns)\n"
                   "summary: Finished · 2 turns\n"
                   "unparsed: Unparsed output: {\"type\": \"assistant\"\n");
  g_free (rows);

  /* A NUL byte in a line. */
  {
    static const gchar nul[] = "{\"type\": \"x\0\"}\n{\"type\": \"result\"}\n";

    rows = parse (GIMP_AGENT_BACKEND_CLAUDE_CODE, nul, sizeof (nul) - 1, 0, 0,
                  NULL);
    g_assert_true (g_str_has_prefix (rows, "unparsed: Unparsed output: "));
    g_assert_true (g_str_has_suffix (rows, "\nsummary: Finished\n"));
    g_free (rows);
  }

  /* Invalid UTF-8 is not valid JSON. */
  rows = parse_text (GIMP_AGENT_BACKEND_CODEX,
                     "{\"type\": \"error\", \"message\": \"\377\376\"}\n");
  g_assert_true (g_str_has_prefix (rows, "unparsed: Unparsed output: "));
  g_free (rows);
}

/* A line longer than the limit is one row with its size, and the next
 * line is read as usual, however the output is cut into pieces.
 */
static void
test_overlong (void)
{
  GString *text = g_string_new (NULL);
  gsize    chunks[] = { 0, 1, 100, 1000 };
  guint    i;

  g_string_append (text, "{\"type\": \"assistant\", \"message\": {\"content\": "
                         "[{\"type\": \"text\", \"text\": \"");
  for (i = 0; i < 5000; i++)
    g_string_append_c (text, 'a' + i % 26);
  g_string_append (text, "\"}]}}\n");
  g_string_append (text, "{\"type\": \"assistant\", \"message\": {\"content\": "
                         "[{\"type\": \"text\", \"text\": \"next\"}]}}\n");

  for (i = 0; i < G_N_ELEMENTS (chunks); i++)
    {
      gchar  *rows = parse (GIMP_AGENT_BACKEND_CLAUDE_CODE, text->str,
                            text->len, chunks[i], 1024, NULL);
      gchar **lines = g_strsplit (rows, "\n", -1);

      g_assert_cmpint (g_strv_length (lines), ==, 3);
      g_assert_true (g_str_has_prefix (lines[0],
                                       "unparsed: Unparsed output (5077 "
                                       "bytes): {\"type\": \"assistant\""));
      /* Shortened, not the whole line. */
      g_assert_cmpint (g_utf8_strlen (lines[0], -1), <, 300);
      g_assert_true (g_str_has_suffix (lines[0], "\342\200\246"));
      g_assert_cmpstr (lines[1], ==, "text: next");
      g_assert_cmpstr (lines[2], ==, "");

      g_strfreev (lines);
      g_free (rows);
    }

  /* An overlong last line without a newline. */
  {
    gsize  len  = strlen (strchr (text->str, '\n'));
    gchar *rows = parse (GIMP_AGENT_BACKEND_CLAUDE_CODE, text->str,
                         text->len - len, 300, 1024, NULL);

    g_assert_true (g_str_has_prefix (rows, "unparsed: Unparsed output (5077 "
                                           "bytes): "));
    g_assert_cmpint (strlen (rows), <, 1000);
    g_free (rows);
  }

  /* The default limit takes long lines. */
  {
    gchar *rows = parse (GIMP_AGENT_BACKEND_CLAUDE_CODE, text->str,
                         text->len, 0, 0, NULL);

    g_assert_true (g_str_has_prefix (rows, "text: abcdefghij"));
    g_free (rows);
  }

  g_string_free (text, TRUE);
}

/* Bidi overrides, zero-width and C1 controls never reach the view; a
 * tool call stays on one line; text keeps its own lines.
 */
static void
test_sanitising (void)
{
  gchar *rows;

  rows = parse_text (GIMP_AGENT_BACKEND_CLAUDE_CODE,
                     "{\"type\": \"assistant\", \"message\": {\"content\": ["
                     "{\"type\": \"text\", \"text\": "
                     "\"evil\\u202Etxt.exe\\u200B \\u0085x\\u0007\\n"
                     "second line\\u2066\"},"
                     "{\"type\": \"tool_use\", \"id\": \"t1\", "
                     "\"name\": \"mcp__gaimp__\\u202Erun\", "
                     "\"input\": {\"a\": \"line\\nbreak\\u200F\"}}]}}\n"
                     "{\"type\": \"user\", \"message\": {\"content\": ["
                     "{\"type\": \"tool_result\", \"tool_use_id\": \"t1\", "
                     "\"content\": \"ok\\u001b[31m\\u2028red\"}]}}\n");

  g_assert_cmpstr (rows, ==,
                   "text: evil\357\277\275txt.exe\357\277\275 "
                   "\357\277\275x\n"
                   "second line\357\277\275\n"
                   "call: mcp__gaimp__\357\277\275run "
                   "{\"a\":\"line\\nbreak\357\277\275\"}\n"
                   "result: mcp__gaimp__\357\277\275run: ok [31m red\n");
  g_free (rows);

  /* The same in pieces of text. */
  rows = parse_text (GIMP_AGENT_BACKEND_GROK_BUILD,
                     "{\"type\": \"text\", \"data\": \"  a\\u202E \"}\n"
                     "{\"type\": \"text\", \"data\": \"b\\u0001\\tc\\n\"}\n"
                     "{\"type\": \"text\", \"data\": \"d\"}\n");
  g_assert_cmpstr (rows, ==, "text: a\357\277\275 b  c\nd\n");
  g_free (rows);
}

/* Very long text is cut, never shown whole. */
static void
test_long_text (void)
{
  GString *text = g_string_new ("{\"type\": \"assistant\", \"message\": "
                                "{\"content\": [{\"type\": \"text\", "
                                "\"text\": \"");
  gchar   *rows;
  guint    i;

  for (i = 0; i < 200; i++)
    g_string_append (text, "a line\\n");
  for (i = 0; i < 2000; i++)
    g_string_append_c (text, 'x');
  g_string_append (text, "\"}]}}\n");

  rows = parse_text (GIMP_AGENT_BACKEND_CLAUDE_CODE, text->str);
  g_assert_cmpint (g_utf8_strlen (rows, -1), <, 60 * 510);
  g_assert_true (g_str_has_suffix (rows, "\342\200\246\n"));
  g_free (rows);

  g_string_free (text, TRUE);
}


/*  Command lines  */

static void
test_session_id (void)
{
  gchar *long_id = g_strnfill (129, 'a');

  g_assert_true (gimp_agent_session_id_valid ("821c7e4d-2bab-4711-b2af-"
                                              "9bd6796eb14c"));
  g_assert_true (gimp_agent_session_id_valid ("a_b.c-1"));
  g_assert_false (gimp_agent_session_id_valid (NULL));
  g_assert_false (gimp_agent_session_id_valid (""));
  g_assert_false (gimp_agent_session_id_valid ("-x"));
  g_assert_false (gimp_agent_session_id_valid ("--dangerously-skip"));
  g_assert_false (gimp_agent_session_id_valid ("a b"));
  g_assert_false (gimp_agent_session_id_valid ("a;rm"));
  g_assert_false (gimp_agent_session_id_valid ("a\nb"));
  g_assert_false (gimp_agent_session_id_valid ("../x/y"));
  g_assert_false (gimp_agent_session_id_valid (long_id));
  long_id[128] = '\0';
  g_assert_true (gimp_agent_session_id_valid (long_id));
  g_free (long_id);

  /* A session ID from the stream that is not safe is not kept. */
  {
    gchar *session = NULL;
    gchar *rows;

    static const gchar line[] = "{\"type\": \"system\", \"subtype\": "
                                "\"init\", \"session_id\": "
                                "\"--resume-evil\"}\n";

    rows = parse (GIMP_AGENT_BACKEND_CLAUDE_CODE, line, strlen (line), 0, 0,
                  &session);
    g_assert_cmpstr (rows, ==, "info: Started\n");
    g_assert_null (session);
    g_free (rows);
  }
}

static void
check_prompt_argv (GimpAgentBackend   backend,
                   const gchar       *prompt,
                   const gchar *const expected[])
{
  gchar **argv = gimp_agent_backend_argv (backend, "/opt/bin/cli", prompt,
                                          NULL);
  guint   i;

  for (i = 0; expected[i]; i++)
    g_assert_cmpstr (argv[i], ==, expected[i]);
  g_assert_null (argv[i]);

  g_strfreev (argv);
}

/* The prompt is one argv element that cannot become an option, whatever
 * it holds.
 */
static void
test_argv (void)
{
  static const gchar prompt[] = "-p --dangerously-skip-permissions \"quoted\" "
                                "'single' $(touch x) `id`\n--second line";
  gchar **argv;

  {
    const gchar *const expected[] =
      { "/opt/bin/cli", "-p", "--output-format", "stream-json", "--verbose",
        "--allowedTools", "mcp__gaimp", "--", prompt, NULL };

    check_prompt_argv (GIMP_AGENT_BACKEND_CLAUDE_CODE, prompt, expected);
  }
  {
    const gchar *const expected[] =
      { "/opt/bin/cli", "exec", "--json", "--skip-git-repo-check", "--",
        prompt, NULL };

    check_prompt_argv (GIMP_AGENT_BACKEND_CODEX, prompt, expected);
  }
  {
    gchar *single = g_strconcat ("--single=", prompt, NULL);
    const gchar *const expected[] =
      { "/opt/bin/cli", "--output-format", "streaming-json", single, NULL };

    check_prompt_argv (GIMP_AGENT_BACKEND_GROK_BUILD, prompt, expected);
    g_free (single);
  }
  {
    /* What GAIMP really sends: the documented separate form. */
    static const gchar context[] = "[GAIMP context: no image is open]\n"
                                   "--help \"x\"";
    const gchar *const expected[] =
      { "/opt/bin/cli", "--output-format", "streaming-json", "--single",
        context, NULL };

    check_prompt_argv (GIMP_AGENT_BACKEND_GROK_BUILD, context, expected);
  }
  {
    gchar *option = g_strconcat ("--prompt=", prompt, NULL);
    const gchar *const expected[] =
      { "/opt/bin/cli", "--output-format", "stream-json", option, NULL };

    check_prompt_argv (GIMP_AGENT_BACKEND_GEMINI_CLI, prompt, expected);
    g_free (option);
  }

  /* An empty prompt is still its own element. */
  {
    const gchar *const expected[] =
      { "/opt/bin/cli", "exec", "--json", "--skip-git-repo-check", "--", "",
        NULL };

    check_prompt_argv (GIMP_AGENT_BACKEND_CODEX, "", expected);
  }

  /* Only Claude Code continues a session, and only a valid one. */
  g_assert_true (gimp_agent_backend_can_resume
                   (GIMP_AGENT_BACKEND_CLAUDE_CODE));
  g_assert_false (gimp_agent_backend_can_resume (GIMP_AGENT_BACKEND_CODEX));
  g_assert_false (gimp_agent_backend_can_resume
                    (GIMP_AGENT_BACKEND_GROK_BUILD));
  g_assert_false (gimp_agent_backend_can_resume
                    (GIMP_AGENT_BACKEND_GEMINI_CLI));

  argv = gimp_agent_backend_argv (GIMP_AGENT_BACKEND_CLAUDE_CODE, "claude",
                                  "hi", "821c7e4d-2bab");
  g_assert_cmpstr (argv[7], ==, "--resume");
  g_assert_cmpstr (argv[8], ==, "821c7e4d-2bab");
  g_assert_cmpstr (argv[9], ==, "--");
  g_assert_cmpstr (argv[10], ==, "hi");
  g_assert_null (argv[11]);
  g_strfreev (argv);

  argv = gimp_agent_backend_argv (GIMP_AGENT_BACKEND_CLAUDE_CODE, "claude",
                                  "hi", "--x");
  g_assert_cmpstr (argv[7], ==, "--");
  g_assert_null (argv[9]);
  g_strfreev (argv);

  argv = gimp_agent_backend_argv (GIMP_AGENT_BACKEND_CODEX, "codex", "hi",
                                  "0199a213");
  g_assert_cmpstr (argv[4], ==, "--");
  g_assert_null (argv[6]);
  g_strfreev (argv);

  /* Every backend is known to the Connect-an-Agent detection. */
  {
    gint b;

    for (b = 0; b < GIMP_AGENT_N_BACKENDS; b++)
      {
        g_assert_nonnull (gimp_agent_backend_id (b));
        g_assert_nonnull (gimp_agent_backend_name (b));

        if (gimp_agent_backend_is_direct (b))
          {
            /* A direct provider has no CLI; the helper runs it. */
            g_assert_cmpint (gimp_agent_backend_client (b), ==,
                             GIMP_AGENT_N_CLIENTS);
            g_assert_nonnull (gimp_agent_backend_provider (b));
            g_assert_cmpint (gimp_agent_backend_from_provider
                               (gimp_agent_backend_provider (b)), ==, b);
            g_assert_true (gimp_agent_backend_can_resume (b));
          }
        else
          {
            g_assert_nonnull (gimp_agent_client_program_name
                                (gimp_agent_backend_client (b)));
            g_assert_null (gimp_agent_backend_provider (b));
          }
      }
  }
}

static JsonObject *
parse_request (const gchar *line,
               JsonParser **parser)
{
  JsonNode *root;
  gsize     n = strlen (line);

  /* One line, ending in its newline. */
  g_assert_cmpint (n, >, 1);
  g_assert_true (line[n - 1] == '\n');
  g_assert_null (memchr (line, '\n', n - 1));

  *parser = json_parser_new ();
  g_assert_true (json_parser_load_from_data (*parser, line, n, NULL));
  root = json_parser_get_root (*parser);
  g_assert_true (JSON_NODE_HOLDS_OBJECT (root));

  return json_node_get_object (root);
}

static void
test_direct (void)
{
  GimpAgentProviderSettings  settings = { NULL, };
  GimpAgentProviderReply    *reply;
  JsonParser                *parser;
  JsonObject                *req;
  gchar                     *line;
  gchar                    **argv;
  const gchar               *output;

  g_assert_false (gimp_agent_backend_is_direct
                    (GIMP_AGENT_BACKEND_CLAUDE_CODE));
  g_assert_true (gimp_agent_backend_is_direct (GIMP_AGENT_BACKEND_ANTHROPIC));
  g_assert_cmpstr (gimp_agent_backend_provider (GIMP_AGENT_BACKEND_GEMINI),
                   ==, "gemini");
  g_assert_cmpint (gimp_agent_backend_from_provider ("nope"), ==,
                   GIMP_AGENT_N_BACKENDS);
  g_assert_cmpint (gimp_agent_backend_from_provider (NULL), ==,
                   GIMP_AGENT_N_BACKENDS);
  g_assert_nonnull (gimp_agent_backend_default_model
                      (GIMP_AGENT_BACKEND_ANTHROPIC));
  g_assert_null (gimp_agent_backend_default_model
                   (GIMP_AGENT_BACKEND_OPENAI_COMPATIBLE));
  g_assert_true (gimp_agent_backend_needs_key (GIMP_AGENT_BACKEND_XAI));
  g_assert_false (gimp_agent_backend_needs_key
                    (GIMP_AGENT_BACKEND_OPENAI_COMPATIBLE));
  g_assert_true (gimp_agent_backend_has_base_url
                   (GIMP_AGENT_BACKEND_OPENAI_COMPATIBLE));
  g_assert_false (gimp_agent_backend_has_base_url
                    (GIMP_AGENT_BACKEND_OPENAI));

  /* The prompt never goes on the helper's command line. */
  argv = gimp_agent_backend_argv (GIMP_AGENT_BACKEND_OPENAI, "/opt/helper",
                                  "--secret prompt", "abc");
  g_assert_cmpstr (argv[0], ==, "/opt/helper");
  g_assert_null (argv[1]);
  g_strfreev (argv);

  /* A run: the prompt (any text) and the snapshot go on stdin. */
  settings.model = "my-model";
  line = gimp_agent_backend_request (GIMP_AGENT_BACKEND_ANTHROPIC, "/cfg",
                                     &settings, "a\nb \"c\" --x",
                                     "0123456789abcdef0123456789abcdef",
                                     3, 7, TRUE);
  req = parse_request (line, &parser);
  g_assert_cmpstr (json_object_get_string_member (req, "mode"), ==, "run");
  g_assert_cmpstr (json_object_get_string_member (req, "provider"), ==,
                   "anthropic");
  g_assert_cmpstr (json_object_get_string_member (req, "model"), ==,
                   "my-model");
  g_assert_cmpstr (json_object_get_string_member (req, "config_dir"), ==,
                   "/cfg");
  g_assert_cmpstr (json_object_get_string_member (req, "prompt"), ==,
                   "a\nb \"c\" --x");
  g_assert_cmpstr (json_object_get_string_member (req, "session_id"), ==,
                   "0123456789abcdef0123456789abcdef");
  g_assert_cmpint (json_object_get_int_member (req, "image_id"), ==, 3);
  g_assert_cmpint (json_object_get_int_member (req, "layer_id"), ==, 7);
  g_assert_true (json_object_get_boolean_member (req, "snapshot"));
  /* Not the OpenAI-compatible one: no base URL to send. */
  g_assert_false (json_object_has_member (req, "base_url"));
  g_assert_false (json_object_has_member (req, "key"));
  g_object_unref (parser);
  g_free (line);

  /* No image, an invalid session, an empty model: left out. */
  settings.model    = "";
  settings.base_url = "http://127.0.0.1:9/v1";
  settings.vision   = TRUE;
  line = gimp_agent_backend_request (GIMP_AGENT_BACKEND_OPENAI_COMPATIBLE,
                                     NULL, &settings, "hi", "--bad id",
                                     0, 7, TRUE);
  req = parse_request (line, &parser);
  g_assert_false (json_object_has_member (req, "model"));
  g_assert_false (json_object_has_member (req, "session_id"));
  g_assert_false (json_object_has_member (req, "image_id"));
  g_assert_false (json_object_has_member (req, "layer_id"));
  g_assert_false (json_object_has_member (req, "snapshot"));
  g_assert_cmpstr (json_object_get_string_member (req, "base_url"), ==,
                   "http://127.0.0.1:9/v1");
  g_assert_true (json_object_get_boolean_member (req, "vision"));
  g_object_unref (parser);
  g_free (line);

  /* The key modes. */
  line = gimp_agent_provider_request (GIMP_AGENT_PROVIDER_HAS_KEY,
                                      GIMP_AGENT_N_BACKENDS, "/cfg", NULL,
                                      NULL);
  req = parse_request (line, &parser);
  g_assert_cmpstr (json_object_get_string_member (req, "mode"), ==,
                   "has-key");
  g_assert_cmpint (json_array_get_length
                     (json_object_get_array_member (req, "providers")), ==,
                   5);
  g_object_unref (parser);
  g_free (line);

  line = gimp_agent_provider_request (GIMP_AGENT_PROVIDER_SET_KEY,
                                      GIMP_AGENT_BACKEND_XAI, NULL, NULL,
                                      "k-1\"2");
  req = parse_request (line, &parser);
  g_assert_cmpstr (json_object_get_string_member (req, "mode"), ==,
                   "set-key");
  g_assert_cmpstr (json_object_get_string_member (req, "provider"), ==,
                   "xai");
  g_assert_cmpstr (json_object_get_string_member (req, "key"), ==, "k-1\"2");
  g_object_unref (parser);
  gimp_agent_secret_free (line);

  line = gimp_agent_provider_request (GIMP_AGENT_PROVIDER_CLEAR_KEY,
                                      GIMP_AGENT_BACKEND_XAI, NULL, NULL,
                                      "ignored");
  req = parse_request (line, &parser);
  g_assert_cmpstr (json_object_get_string_member (req, "mode"), ==,
                   "clear-key");
  g_assert_false (json_object_has_member (req, "key"));
  g_object_unref (parser);
  g_free (line);

  line = gimp_agent_provider_request (GIMP_AGENT_PROVIDER_TEST,
                                      GIMP_AGENT_BACKEND_GEMINI, NULL, NULL,
                                      NULL);
  req = parse_request (line, &parser);
  g_assert_cmpstr (json_object_get_string_member (req, "mode"), ==, "test");
  g_assert_false (json_object_has_member (req, "key"));
  g_object_unref (parser);
  g_free (line);

  gimp_agent_secret_free (NULL);

  /* The helper's answers. */
  reply = gimp_agent_provider_reply_parse (NULL, 0);
  g_assert_cmpint (reply->key_set[GIMP_AGENT_BACKEND_ANTHROPIC], ==, -1);
  g_assert_null (reply->message);
  gimp_agent_provider_reply_free (reply);

  output =
    "{\"type\":\"key\",\"provider\":\"anthropic\",\"set\":true}\n"
    "{\"type\":\"key\",\"provider\":\"openai\",\"set\":false}\n"
    "{\"type\":\"key\",\"provider\":\"xai\",\"set\":\"yes\"}\n"
    "{\"type\":\"key\",\"provider\":\"claude-code\",\"set\":true}\n"
    "not json\n"
    "{\"type\":\"test\",\"ok\":true,\"message\":\"Works\\u202e.\"}\n";
  reply = gimp_agent_provider_reply_parse (output, strlen (output));
  g_assert_cmpint (reply->key_set[GIMP_AGENT_BACKEND_ANTHROPIC], ==, 1);
  g_assert_cmpint (reply->key_set[GIMP_AGENT_BACKEND_OPENAI], ==, 0);
  g_assert_cmpint (reply->key_set[GIMP_AGENT_BACKEND_XAI], ==, -1);
  g_assert_cmpint (reply->key_set[GIMP_AGENT_BACKEND_CLAUDE_CODE], ==, -1);
  g_assert_true (reply->have_test);
  g_assert_true (reply->test_ok);
  g_assert_false (reply->error);
  /* Display-safe: the bidi override is gone. */
  g_assert_null (strstr (reply->message, "\342\200\256"));
  g_assert_true (g_str_has_prefix (reply->message, "Works"));
  gimp_agent_provider_reply_free (reply);

  output = "{\"type\":\"error\",\"message\":\"No keyring.\"}";
  reply = gimp_agent_provider_reply_parse (output, strlen (output));
  g_assert_true (reply->error);
  g_assert_false (reply->have_test);
  g_assert_cmpstr (reply->message, ==, "No keyring.");
  gimp_agent_provider_reply_free (reply);
}

static void
test_direct_stream (void)
{
  /* The helper speaks the Claude-shaped events. */
  static const gchar text[] =
    "{\"type\":\"system\",\"subtype\":\"init\","
    "\"session_id\":\"0123456789abcdef0123456789abcdef\","
    "\"model\":\"Anthropic API \302\267 m\"}\n"
    "{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":"
    "\"tool_use\",\"id\":\"t1\",\"name\":\"mcp__gaimp__echo\","
    "\"input\":{}}]}}\n"
    "{\"type\":\"error\",\"message\":\"Anthropic API: the API key was "
    "rejected (401).\"}\n";
  gchar *session_id = NULL;
  gchar *rows;

  rows = parse (GIMP_AGENT_BACKEND_ANTHROPIC, text, sizeof (text) - 1, 0, 0,
                &session_id);
  g_assert_cmpstr (session_id, ==, "0123456789abcdef0123456789abcdef");
  g_assert_nonnull (strstr (rows, "call: "));
  g_assert_true (g_str_has_suffix (rows, "error: Anthropic API: the API key "
                                         "was rejected (401).\n"));
  g_free (session_id);
  g_free (rows);
}

static void
test_direct_notice (void)
{
  /* The helper's notes (cut-off answer, refusal, tool call cap) show as
   * info rows; a CLI's unknown system subtypes stay hidden.  The success
   * result carries no text: the answer was in the assistant event.
   */
  static const gchar text[] =
    "{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":"
    "\"text\",\"text\":\"Half an ans\"}]}}\n"
    "{\"type\":\"system\",\"subtype\":\"notice\",\"message\":\"The answer "
    "from Anthropic was cut off at the output limit (stop_reason: "
    "max_tokens).\"}\n"
    "{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,"
    "\"num_turns\":1,\"result\":\"\"}\n";
  gchar *rows;

  rows = parse (GIMP_AGENT_BACKEND_ANTHROPIC, text, sizeof (text) - 1, 0, 0,
                NULL);
  g_assert_nonnull (strstr (rows, "text: Half an ans\n"));
  g_assert_nonnull (strstr (rows, "info: The answer from Anthropic was cut "
                                  "off at the output limit (stop_reason: "
                                  "max_tokens).\n"));
  g_assert_null (strstr (rows, "error"));
  g_free (rows);

  rows = parse (GIMP_AGENT_BACKEND_CLAUDE_CODE, text, sizeof (text) - 1, 0, 0,
                NULL);
  g_assert_null (strstr (rows, "info: The answer"));
  g_free (rows);
}

static void
test_api_key_valid (void)
{
  gchar *big;

  g_assert_true (gimp_agent_api_key_valid ("sk-ant-0123456789_abc"));
  g_assert_true (gimp_agent_api_key_valid ("AIza0123456789-._~+/="));
  g_assert_false (gimp_agent_api_key_valid (NULL));
  g_assert_false (gimp_agent_api_key_valid (""));
  g_assert_false (gimp_agent_api_key_valid ("short"));
  g_assert_false (gimp_agent_api_key_valid ("sk-0123456789\"x"));
  g_assert_false (gimp_agent_api_key_valid ("sk-0123456789\\x"));
  g_assert_false (gimp_agent_api_key_valid ("sk-0123 456789"));
  g_assert_false (gimp_agent_api_key_valid ("sk-0123\t456789"));
  g_assert_false (gimp_agent_api_key_valid ("sk-0123456789\n"));
  g_assert_false (gimp_agent_api_key_valid ("sk-0123456789\177"));
  g_assert_false (gimp_agent_api_key_valid ("sk-0123456789\303\251"));

  big = g_strnfill (GIMP_AGENT_API_KEY_MAX, 'a');
  g_assert_true (gimp_agent_api_key_valid (big));
  g_free (big);
  big = g_strnfill (GIMP_AGENT_API_KEY_MAX + 1, 'a');
  g_assert_false (gimp_agent_api_key_valid (big));
  g_free (big);
}

static void
test_prompt (void)
{
  const gint  layers[] = { 4, 7 };
  gchar      *text;
  gchar      *prompt;
  gchar      *big;

  text = gimp_agent_assistant_context (3, "photo.png", 640, 480, layers, 2);
  g_assert_cmpstr (text, ==,
                   "[GAIMP context: active image ID 3 \"photo.png\", "
                   "640x480 px; selected layer IDs: 4, 7]");
  g_free (text);

  text = gimp_agent_assistant_context (3, "x\n\342\200\256y", 1, 2, NULL, 0);
  g_assert_cmpstr (text, ==,
                   "[GAIMP context: active image ID 3 \"x \357\277\275y\", "
                   "1x2 px; no layer selected]");
  g_free (text);

  text = gimp_agent_assistant_context (0, NULL, 0, 0, NULL, 0);
  g_assert_cmpstr (text, ==, "[GAIMP context: no image is open]");
  g_free (text);

  text = gimp_agent_assistant_about (3, "photo.png", 7, "Sky\nlayer");
  g_assert_cmpstr (text, ==,
                   "About layer \"Sky layer\" (ID 7) in image \"photo.png\" "
                   "(ID 3): ");
  g_free (text);

  text = gimp_agent_assistant_about (3, "photo.png", 0, NULL);
  g_assert_cmpstr (text, ==, "About image \"photo.png\" (ID 3): ");
  g_free (text);

  /* A second ask replaces the first prefix, never the user's draft. */
  {
    const gchar *old = "About image \"\303\251.png\" (ID 3): ";

    g_assert_cmpint (gimp_agent_assistant_about_len (
                       "About image \"\303\251.png\" (ID 3): make it red",
                       old), ==, g_utf8_strlen (old, -1));
    g_assert_cmpint (gimp_agent_assistant_about_len ("make it red", old),
                     ==, 0);
    g_assert_cmpint (gimp_agent_assistant_about_len (
                       "my note About image \"\303\251.png\" (ID 3): ",
                       old), ==, 0);
    g_assert_cmpint (gimp_agent_assistant_about_len ("About image", old),
                     ==, 0);
    g_assert_cmpint (gimp_agent_assistant_about_len ("x", NULL), ==, 0);
    g_assert_cmpint (gimp_agent_assistant_about_len ("x", ""), ==, 0);
    g_assert_cmpint (gimp_agent_assistant_about_len (NULL, old), ==, 0);
  }

  /* The context comes first, so the prompt never starts with "-". */
  prompt = gimp_agent_assistant_prompt ("[GAIMP context: no image is open]",
                                        "-rf \"x\"\nmore");
  g_assert_cmpstr (prompt, ==,
                   "[GAIMP context: no image is open]\n\n-rf \"x\"\nmore");
  g_free (prompt);

  /* A huge prompt is cut, on a character boundary. */
  big = g_strnfill (GIMP_AGENT_ASSISTANT_MAX_PROMPT * 2, 'a');
  memcpy (big + GIMP_AGENT_ASSISTANT_MAX_PROMPT - 1, "\303\251", 2);
  prompt = gimp_agent_assistant_prompt ("c", big);
  g_assert_true (g_utf8_validate (prompt, -1, NULL));
  g_assert_cmpint (g_utf8_strlen (prompt, -1), ==,
                   GIMP_AGENT_ASSISTANT_MAX_PROMPT + 3);
  g_free (prompt);
  g_free (big);
}


/*  Running and stopping  */

#ifndef G_OS_WIN32
/* A zombie nobody reaps (no init in a container) counts as gone, and so
 * does one that is reaped between the kill() and the read: the
 * process state comes from /proc only, and a missing entry is gone.
 */
static gboolean
process_alive (gint pid)
{
  gchar    *stat_path = g_strdup_printf ("/proc/%d/stat", pid);
  gchar    *stat      = NULL;
  gboolean  alive     = FALSE;

  if (kill (pid, 0) == 0 &&
      g_file_get_contents (stat_path, &stat, NULL, NULL))
    {
      const gchar *end = strrchr (stat, ')');

      alive = ! (end && end[1] == ' ' && (end[2] == 'Z' || end[2] == 'X'));
    }

  g_free (stat);
  g_free (stat_path);

  return alive;
}

typedef struct
{
  GString  *out;
  gboolean  eof;
} ReadState;

static void
read_some (GObject      *source,
           GAsyncResult *result,
           gpointer      data)
{
  ReadState *state = data;
  GBytes    *bytes;

  bytes = g_input_stream_read_bytes_finish (G_INPUT_STREAM (source), result,
                                            NULL);

  if (bytes && g_bytes_get_size (bytes))
    {
      g_string_append_len (state->out, g_bytes_get_data (bytes, NULL),
                           g_bytes_get_size (bytes));
      g_input_stream_read_bytes_async (G_INPUT_STREAM (source), 4096,
                                       G_PRIORITY_DEFAULT, NULL, read_some,
                                       state);
    }
  else
    {
      state->eof = TRUE;
    }

  if (bytes)
    g_bytes_unref (bytes);
}

/* A fake CLI that prints a line, ignores SIGTERM and leaves a grandchild
 * holding its output open: Stop ends the whole group, and the output
 * ends, so the dock is never left waiting.  The prompt arrives as it
 * was typed.
 */
static void
test_stop (void)
{
  gchar               *dir;
  gchar               *cli;
  gchar               *pidfile;
  gchar               *argfile;
  gchar               *script;
  gchar              **argv;
  gchar               *args;
  GimpAgentConnectEnv *env;
  GSubprocess         *process;
  GError              *error = NULL;
  ReadState            state = { g_string_new (NULL), FALSE };
  GimpAgentGroup      *group = NULL;
  gint                 pid;
  gint                 tries;
  gint64               start;
  static const gchar   prompt[] = "-p \"x\" 'y' $(id)\nz";

  dir = g_dir_make_tmp ("gaimp-assistant-XXXXXX", &error);
  g_assert_no_error (error);

  cli     = g_build_filename (dir, "claude", NULL);
  pidfile = g_build_filename (dir, "grandchild.pid", NULL);
  argfile = g_build_filename (dir, "args", NULL);
  script  = g_strdup_printf ("#!/bin/sh\n"
                             "trap '' TERM\n"
                             "for a in \"$@\"; do printf '%%s\\0' \"$a\"; "
                             "done > '%s'\n"
                             "sleep 60 &\n"
                             "echo $! > '%s'\n"
                             "echo '{\"type\":\"system\",\"subtype\":"
                             "\"init\",\"session_id\":\"s1\"}'\n"
                             "sleep 60\n", argfile, pidfile);
  g_file_set_contents (cli, script, -1, &error);
  g_assert_no_error (error);
  g_assert_cmpint (g_chmod (cli, 0700), ==, 0);

  env  = gimp_agent_connect_env_new ("/opt/gaimp/bin/gaimp-mcp");
  argv = gimp_agent_backend_argv (GIMP_AGENT_BACKEND_CLAUDE_CODE, cli,
                                  prompt, NULL);

  process = gimp_agent_process_spawn ((const gchar * const *) argv, env,
                                      G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                      G_SUBPROCESS_FLAGS_STDERR_SILENCE |
                                      G_SUBPROCESS_FLAGS_STDIN_INHERIT,
                                      dir, &group, &error);
  g_assert_no_error (error);
  g_assert_nonnull (process);
  g_assert_nonnull (group);
  g_assert_cmpint (gimp_agent_group_get_id (group), >, 1);
  g_assert_cmpint (gimp_agent_group_get_id (group), !=, getpgrp ());
  g_assert_cmpint (getpgid (g_ascii_strtoll (g_subprocess_get_identifier
                                             (process), NULL, 10)),
                   ==, gimp_agent_group_get_id (group));

  g_input_stream_read_bytes_async (g_subprocess_get_stdout_pipe (process),
                                   4096, G_PRIORITY_DEFAULT, NULL, read_some,
                                   &state);

  /* Wait for the first line. */
  for (tries = 0; tries < 100 && ! strchr (state.out->str, '\n'); tries++)
    {
      while (g_main_context_iteration (NULL, FALSE));
      g_usleep (G_USEC_PER_SEC / 20);
    }
  g_assert_true (g_str_has_prefix (state.out->str, "{\"type\":\"system\""));

  /* The prompt is one argument after "--". */
  {
    gsize len;

    g_file_get_contents (argfile, &args, &len, &error);
    g_assert_no_error (error);
    g_assert_cmpint (len, >, sizeof (prompt));
    g_assert_cmpmem (args + len - sizeof (prompt) - 3, sizeof (prompt) + 3,
                     "--\0-p \"x\" 'y' $(id)\nz", sizeof (prompt) + 3);
    g_free (args);
  }

  start = g_get_monotonic_time ();
  gimp_agent_group_stop (group);
  g_assert_false (gimp_agent_group_is_ended (group));

  /* SIGTERM is ignored; the SIGKILL one second later ends it all. */
  for (tries = 0; tries < 100 && ! state.eof; tries++)
    {
      while (g_main_context_iteration (NULL, FALSE));
      g_usleep (G_USEC_PER_SEC / 20);
    }
  g_assert_true (state.eof);
  g_assert_cmpint (g_get_monotonic_time () - start, <, 4 * G_USEC_PER_SEC);

  {
    gchar *pid_text = NULL;

    g_file_get_contents (pidfile, &pid_text, NULL, &error);
    g_assert_no_error (error);
    pid = atoi (pid_text);
    g_assert_cmpint (pid, >, 1);
    g_free (pid_text);
  }
  for (tries = 0; tries < 50 && process_alive (pid); tries++)
    {
      while (g_main_context_iteration (NULL, FALSE));
      g_usleep (G_USEC_PER_SEC / 10);
    }
  g_assert_false (process_alive (pid));

  /* And GAIMP has reaped it. */
  for (tries = 0; tries < 50 && g_subprocess_get_identifier (process);
       tries++)
    {
      while (g_main_context_iteration (NULL, FALSE));
      g_usleep (G_USEC_PER_SEC / 10);
    }
  g_assert_null (g_subprocess_get_identifier (process));

  /* Stopping again is harmless. */
  for (tries = 0; tries < 50 && ! gimp_agent_group_is_ended (group); tries++)
    {
      while (g_main_context_iteration (NULL, FALSE));
      g_usleep (G_USEC_PER_SEC / 10);
    }
  g_assert_true (gimp_agent_group_is_ended (group));
  g_assert_cmpint (gimp_agent_group_get_id (group), ==, 0);
  gimp_agent_group_stop (group);
  gimp_agent_group_unref (group);

  g_object_unref (process);
  g_strfreev (argv);
  gimp_agent_connect_env_free (env);
  g_string_free (state.out, TRUE);

  g_unlink (cli);
  g_unlink (pidfile);
  g_unlink (argfile);
  g_rmdir (dir);
  g_free (script);
  g_free (argfile);
  g_free (pidfile);
  g_free (cli);
  g_free (dir);
}

/*  The group outlives the CLI: what the CLI started is killed whatever
 *  the CLI itself does.
 */

typedef struct
{
  gchar          *dir;
  gchar          *pidfile;
  GSubprocess    *process;
  GimpAgentGroup *group;
  gint            child;  /* what the CLI started */
} Fake;

/* @body runs in sh; it must start "sleep 60" in the background with its
 * stdout and stderr closed, and write its PID to "$1".
 */
static void
fake_spawn (Fake        *fake,
            const gchar *body)
{
  GimpAgentConnectEnv *env;
  GError              *error = NULL;
  gchar               *cli;
  gchar               *script;
  gchar               *pid_text = NULL;
  gint                 tries;

  fake->dir = g_dir_make_tmp ("gaimp-assistant-XXXXXX", &error);
  g_assert_no_error (error);
  fake->pidfile = g_build_filename (fake->dir, "child.pid", NULL);
  fake->group   = NULL;

  cli    = g_build_filename (fake->dir, "cli", NULL);
  script = g_strdup_printf ("#!/bin/sh\n%s\n", body);
  g_file_set_contents (cli, script, -1, &error);
  g_assert_no_error (error);
  g_assert_cmpint (g_chmod (cli, 0700), ==, 0);

  {
    const gchar *argv[] = { cli, fake->pidfile, NULL };

    env = gimp_agent_connect_env_new ("/opt/gaimp/bin/gaimp-mcp");
    fake->process = gimp_agent_process_spawn (argv, env,
                                              G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
                                              G_SUBPROCESS_FLAGS_STDERR_SILENCE |
                                              G_SUBPROCESS_FLAGS_STDIN_INHERIT,
                                              fake->dir, &fake->group,
                                              &error);
    gimp_agent_connect_env_free (env);
  }
  g_assert_no_error (error);
  g_assert_nonnull (fake->process);

  for (tries = 0; tries < 100; tries++)
    {
      if (g_file_get_contents (fake->pidfile, &pid_text, NULL, NULL) &&
          strchr (pid_text, '\n'))
        break;

      g_clear_pointer (&pid_text, g_free);
      g_usleep (G_USEC_PER_SEC / 20);
    }
  g_assert_nonnull (pid_text);
  fake->child = atoi (pid_text);
  g_assert_cmpint (fake->child, >, 1);
  g_assert_true (process_alive (fake->child));
  g_free (pid_text);

  g_unlink (cli);
  g_free (script);
  g_free (cli);
}

/* Runs the main loop until @pid is gone or @seconds have passed, and
 * returns how long that took in µs.
 */
static gint64
wait_gone (gint   pid,
           gfloat seconds)
{
  gint64 start = g_get_monotonic_time ();

  while (process_alive (pid) &&
         g_get_monotonic_time () - start < seconds * G_USEC_PER_SEC)
    {
      while (g_main_context_iteration (NULL, FALSE));
      g_usleep (G_USEC_PER_SEC / 50);
    }

  return g_get_monotonic_time () - start;
}

static void
fake_free (Fake *fake)
{
  if (process_alive (fake->child))
    kill (fake->child, SIGKILL);

  g_clear_pointer (&fake->group, gimp_agent_group_unref);
  g_clear_object (&fake->process);
  g_unlink (fake->pidfile);
  g_rmdir (fake->dir);
  g_free (fake->pidfile);
  g_free (fake->dir);
}

#define CHILD_IGNORES_TERM \
  "(trap '' TERM; exec sleep 60) >/dev/null 2>&1 </dev/null &\n" \
  "echo $! > \"$1\"\n"

/* The CLI exits on SIGTERM, what it started ignores it: one Stop still
 * kills that, a second later.
 */
static void
test_stop_leader_exits (void)
{
  Fake   fake;
  gint64 took;

  fake_spawn (&fake, CHILD_IGNORES_TERM "exec sleep 60");

  gimp_agent_group_stop (fake.group);

  took = wait_gone (fake.child, 4.0);
  g_assert_false (process_alive (fake.child));
  g_assert_cmpint (took, >=, G_USEC_PER_SEC / 2);
  g_assert_cmpint (took, <, 3 * G_USEC_PER_SEC);
  g_assert_true (gimp_agent_group_is_ended (fake.group));

  fake_free (&fake);
}

/* Both ignore SIGTERM: a second Stop kills them all at once. */
static void
test_stop_twice (void)
{
  Fake   fake;
  gint64 took;
  gint   cli;

  fake_spawn (&fake, "trap '' TERM\n" CHILD_IGNORES_TERM "sleep 60\n"
                     "sleep 60");
  cli = g_ascii_strtoll (g_subprocess_get_identifier (fake.process), NULL,
                         10);

  gimp_agent_group_stop (fake.group);
  g_usleep (G_USEC_PER_SEC / 10);
  gimp_agent_group_stop (fake.group);
  g_assert_true (gimp_agent_group_is_ended (fake.group));

  took = wait_gone (fake.child, 2.0);
  g_assert_false (process_alive (fake.child));
  g_assert_cmpint (took, <, G_USEC_PER_SEC / 2);

  /* The CLI too. */
  wait_gone (cli, 2.0);
  g_assert_false (process_alive (cli));

  fake_free (&fake);
}

/* The CLI exits by itself and leaves a child running: stopping the
 * group afterwards still reaches it.
 */
static void
test_stop_after_exit (void)
{
  Fake   fake;
  gint   tries;
  gint64 took;

  fake_spawn (&fake, CHILD_IGNORES_TERM "exit 0");

  for (tries = 0; tries < 100 && g_subprocess_get_identifier (fake.process);
       tries++)
    {
      while (g_main_context_iteration (NULL, FALSE));
      g_usleep (G_USEC_PER_SEC / 20);
    }
  g_assert_null (g_subprocess_get_identifier (fake.process));
  g_assert_true (process_alive (fake.child));
  g_assert_false (gimp_agent_group_is_ended (fake.group));

  gimp_agent_group_stop (fake.group);

  took = wait_gone (fake.child, 4.0);
  g_assert_false (process_alive (fake.child));
  g_assert_cmpint (took, <, 3 * G_USEC_PER_SEC / 2);

  fake_free (&fake);
}

/* Dropping the last reference kills what is left, at once. */
static void
test_stop_unref (void)
{
  Fake   fake;
  gint64 took;

  fake_spawn (&fake, CHILD_IGNORES_TERM "exit 0");

  g_clear_pointer (&fake.group, gimp_agent_group_unref);

  took = wait_gone (fake.child, 2.0);
  g_assert_false (process_alive (fake.child));
  g_assert_cmpint (took, <, G_USEC_PER_SEC / 2);

  fake_free (&fake);
}

/* Quitting: no main loop, nothing left when it returns. */
static void
test_stop_terminate (void)
{
  Fake   fake;
  gint64 start;
  gint   cli;

  fake_spawn (&fake, "trap '' TERM\n" CHILD_IGNORES_TERM "sleep 60\n"
                     "sleep 60");
  cli = g_ascii_strtoll (g_subprocess_get_identifier (fake.process), NULL,
                         10);

  start = g_get_monotonic_time ();
  gimp_agent_group_terminate (fake.group, 1000);
  g_assert_cmpint (g_get_monotonic_time () - start, <,
                   3 * G_USEC_PER_SEC / 2);
  g_assert_true (gimp_agent_group_is_ended (fake.group));

  /* SIGKILL is delivered by the time kill() returns, but the processes
   * may take a moment to go.
   */
  {
    gint tries;

    for (tries = 0;
         tries < 50 && (process_alive (fake.child) || process_alive (cli));
         tries++)
      g_usleep (G_USEC_PER_SEC / 50);
  }
  g_assert_false (process_alive (fake.child));
  g_assert_false (process_alive (cli));

  fake_free (&fake);
}
#endif


int
main (int    argc,
      char **argv)
{
  g_test_init (&argc, &argv, NULL);

  g_test_add_func ("/gaimp/agent-assistant/claude-code", test_claude_code);
  g_test_add_func ("/gaimp/agent-assistant/codex", test_codex);
  g_test_add_func ("/gaimp/agent-assistant/grok-build", test_grok_build);
  g_test_add_func ("/gaimp/agent-assistant/gemini-cli", test_gemini_cli);
  g_test_add_func ("/gaimp/agent-assistant/bad-lines", test_bad_lines);
  g_test_add_func ("/gaimp/agent-assistant/overlong", test_overlong);
  g_test_add_func ("/gaimp/agent-assistant/sanitising", test_sanitising);
  g_test_add_func ("/gaimp/agent-assistant/long-text", test_long_text);
  g_test_add_func ("/gaimp/agent-assistant/session-id", test_session_id);
  g_test_add_func ("/gaimp/agent-assistant/argv", test_argv);
  g_test_add_func ("/gaimp/agent-assistant/direct", test_direct);
  g_test_add_func ("/gaimp/agent-assistant/direct-stream",
                   test_direct_stream);
  g_test_add_func ("/gaimp/agent-assistant/direct-notice",
                   test_direct_notice);
  g_test_add_func ("/gaimp/agent-assistant/api-key-valid",
                   test_api_key_valid);
  g_test_add_func ("/gaimp/agent-assistant/prompt", test_prompt);
#ifndef G_OS_WIN32
  g_test_add_func ("/gaimp/agent-assistant/stop", test_stop);
  g_test_add_func ("/gaimp/agent-assistant/stop-leader-exits",
                   test_stop_leader_exits);
  g_test_add_func ("/gaimp/agent-assistant/stop-twice", test_stop_twice);
  g_test_add_func ("/gaimp/agent-assistant/stop-after-exit",
                   test_stop_after_exit);
  g_test_add_func ("/gaimp/agent-assistant/stop-unref", test_stop_unref);
  g_test_add_func ("/gaimp/agent-assistant/stop-terminate",
                   test_stop_terminate);
#endif

  return g_test_run ();
}
