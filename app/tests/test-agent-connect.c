/* GAIMP - AI-native image editor
 * Copyright (C) 2026 The GAIMP authors
 *
 * test-agent-connect.c
 * Unit tests for app/widgets/gimpagentconnect.c: merging the "gaimp"
 * entry into client config files, detecting clients and running client
 * commands.  Everything happens under a temporary HOME and PATH.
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
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "widgets/gimpagentbridge.h"
#include "widgets/gimpagentconnect.h"


#define SHIM "/opt/gaimp/bin/gaimp-mcp"


static gchar *
fixture (const gchar *name)
{
  const gchar *dir = g_getenv ("GAIMP_CONNECT_FIXTURES");
  gchar       *path;
  gchar       *text = NULL;
  GError      *error = NULL;

  g_assert_nonnull (dir);

  path = g_build_filename (dir, name, NULL);
  g_file_get_contents (path, &text, NULL, &error);
  g_assert_no_error (error);
  g_free (path);

  return text;
}

static gboolean
contains (const gchar *haystack,
          const gchar *needle)
{
  return haystack && strstr (haystack, needle) != NULL;
}

static gint
count (const gchar *haystack,
       const gchar *needle)
{
  gint         n = 0;
  const gchar *p = haystack;

  while ((p = strstr (p, needle)))
    {
      n++;
      p += strlen (needle);
    }

  return n;
}


/*  TOML  */

static void
test_toml_merge_new (void)
{
  gchar    *orig = fixture ("codex-config.toml");
  gchar    *merged;
  gchar    *again;
  gchar    *removed;
  gchar    *command;
  gboolean  changed;
  GError   *error = NULL;

  merged = gimp_agent_toml_merge (orig, SHIM, NULL, &changed, &error);
  g_assert_no_error (error);
  g_assert_true (changed);

  /* Appended: everything the user wrote is still there, unchanged. */
  g_assert_true (g_str_has_prefix (merged, orig));
  g_assert_true (contains (merged,
                           "\n[mcp_servers.gaimp]\n"
                           "command = \"" SHIM "\"\n"
                           "args = []\n"
                           "startup_timeout_sec = 120\n"
                           "tool_timeout_sec = 120\n"));
  g_assert_false (contains (strstr (merged, "\n[mcp_servers.gaimp]\n"),
                            "env ="));
  /* The [mcp_servers.gaimp] inside the multi-line string is not a table. */
  g_assert_cmpint (count (merged, "[mcp_servers.gaimp]"), ==, 2);

  command = gimp_agent_toml_get_command (merged, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (command, ==, SHIM);
  g_free (command);

  command = gimp_agent_toml_get_command (orig, &error);
  g_assert_no_error (error);
  g_assert_null (command);

  /* Idempotent. */
  again = gimp_agent_toml_merge (merged, SHIM, NULL, &changed, &error);
  g_assert_no_error (error);
  g_assert_false (changed);
  g_assert_cmpstr (again, ==, merged);
  g_free (again);

  /* Disconnecting gives back the original file. */
  removed = gimp_agent_toml_remove (merged, &changed, &error);
  g_assert_no_error (error);
  g_assert_true (changed);
  g_assert_cmpstr (removed, ==, orig);

  g_free (removed);
  removed = gimp_agent_toml_remove (orig, &changed, &error);
  g_assert_no_error (error);
  g_assert_false (changed);
  g_assert_cmpstr (removed, ==, orig);

  g_free (removed);
  g_free (merged);
  g_free (orig);
}

static void
test_toml_merge_existing (void)
{
  gchar    *orig = fixture ("grok-config.toml");
  gchar    *merged;
  gchar    *again;
  gchar    *removed;
  gchar    *command;
  gboolean  changed;
  GError   *error = NULL;

  command = gimp_agent_toml_get_command (orig, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (command, ==, "/opt/old/bin/gaimp-mcp");
  g_free (command);

  merged = gimp_agent_toml_merge (orig, SHIM, NULL, &changed, &error);
  g_assert_no_error (error);
  g_assert_true (changed);

  g_assert_true (contains (merged,
                           "[mcp_servers.gaimp]\n"
                           "command = \"" SHIM "\"\n"
                           "args = []\n"
                           "enabled = true\n"
                           "tool_timeout_sec = 300\n"
                           "startup_timeout_sec = 120\n"
                           "\n"
                           "[mcp_servers.gaimp.tool_timeouts]\n"
                           "image_export = 600\n"));
  g_assert_true (g_str_has_prefix (merged,
                                   "# Grok Build user config (fixture).\n"
                                   "[ui]\ntheme = \"dark\"\n"));
  g_assert_true (g_str_has_suffix (merged,
                                   "[mcp_servers.other]\n"
                                   "url = \"https://example.invalid/mcp\"\n"));
  g_assert_cmpint (count (merged, "[mcp_servers.gaimp]"), ==, 1);

  again = gimp_agent_toml_merge (merged, SHIM, NULL, &changed, &error);
  g_assert_no_error (error);
  g_assert_false (changed);
  g_assert_cmpstr (again, ==, merged);
  g_free (again);

  removed = gimp_agent_toml_remove (merged, &changed, &error);
  g_assert_no_error (error);
  g_assert_true (changed);
  g_assert_cmpstr (removed, ==,
                   "# Grok Build user config (fixture).\n"
                   "[ui]\n"
                   "theme = \"dark\"\n"
                   "\n"
                   "[mcp_servers.other]\n"
                   "url = \"https://example.invalid/mcp\"\n");

  g_free (removed);
  g_free (merged);
  g_free (orig);
}

static void
test_toml_env_quoting (void)
{
  const gchar *odd = "/opt/a \"b\"\\c/bin/gaimp-mcp";
  gchar       *merged;
  gchar       *again;
  gchar       *command;
  gboolean     changed;
  GError      *error = NULL;

  merged = gimp_agent_toml_merge ("", odd, "/tmp/gaimp cfg", &changed,
                                  &error);
  g_assert_no_error (error);
  g_assert_true (changed);
  g_assert_true (contains (merged,
                           "command = \"/opt/a \\\"b\\\"\\\\c/bin/gaimp-mcp\"\n"));
  g_assert_true (contains (merged,
                           "env = { GIMP3_DIRECTORY = \"/tmp/gaimp cfg\" }\n"));

  command = gimp_agent_toml_get_command (merged, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (command, ==, odd);
  g_free (command);

  /* A new GIMP3_DIRECTORY replaces the env line. */
  again = gimp_agent_toml_merge (merged, odd, "/other", &changed, &error);
  g_assert_no_error (error);
  g_assert_true (changed);
  g_assert_true (contains (again, "env = { GIMP3_DIRECTORY = \"/other\" }\n"));
  g_assert_cmpint (count (again, "env ="), ==, 1);

  g_free (again);
  g_free (merged);
}

static void
test_toml_crlf (void)
{
  const gchar *orig = "a = 1\r\n[b]\r\nc = 2\r\n";
  gchar       *merged;
  gchar       *removed;
  gboolean     changed;
  GError      *error = NULL;

  merged = gimp_agent_toml_merge (orig, SHIM, NULL, &changed, &error);
  g_assert_no_error (error);
  g_assert_true (g_str_has_prefix (merged, orig));
  g_assert_true (contains (merged, "\r\n[mcp_servers.gaimp]\r\n"));
  g_assert_false (contains (merged, "\"\n"));

  removed = gimp_agent_toml_remove (merged, &changed, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (removed, ==, orig);

  g_free (removed);
  g_free (merged);
}

static void
test_toml_conflicts (void)
{
  const gchar *names[] =
  {
    "conflict-inline.toml",
    "conflict-dotted.toml",
    "conflict-twice.toml",
    "conflict-array.toml",
    "broken.toml",
  };
  gint i;

  for (i = 0; i < G_N_ELEMENTS (names); i++)
    {
      gchar    *text = fixture (names[i]);
      gchar    *out;
      gboolean  changed = TRUE;
      GError   *error   = NULL;

      g_test_message ("%s", names[i]);

      out = gimp_agent_toml_merge (text, SHIM, NULL, &changed, &error);
      g_assert_null (out);
      g_assert_false (changed);
      g_assert_nonnull (error);
      g_clear_error (&error);

      out = gimp_agent_toml_remove (text, &changed, &error);
      g_assert_null (out);
      g_assert_nonnull (error);
      g_clear_error (&error);

      g_free (text);
    }

  /* A dotted env key only matters when GAIMP sets env. */
  {
    gchar    *text = fixture ("conflict-dotted-env.toml");
    gchar    *out;
    gboolean  changed;
    GError   *error = NULL;

    out = gimp_agent_toml_merge (text, SHIM, NULL, &changed, &error);
    g_assert_no_error (error);
    g_assert_true (changed);
    g_free (out);

    out = gimp_agent_toml_merge (text, SHIM, "/x", &changed, &error);
    g_assert_null (out);
    g_assert_nonnull (error);
    g_clear_error (&error);

    g_free (text);
  }
}

/* Someone else's "gaimp" entry is rebuilt with GAIMP's keys only, and
 * Disconnect leaves it alone.
 */
static void
test_toml_foreign (void)
{
  const gchar *orig =
    "[x]\na = 1\n\n"
    "[mcp_servers.gaimp]\n"
    "command = \"node\"\n"
    "args = [\"srv.js\"]\n"
    "cwd = \"/w\"\n"
    "enabled = false\n"
    "env = { A = \"1\" }\n"
    "\n[y]\nb = 2\n";
  gchar       *merged;
  gchar       *again;
  gchar       *removed;
  gchar       *command;
  gboolean     changed;
  GError      *error = NULL;

  merged = gimp_agent_toml_merge (orig, SHIM, NULL, &changed, &error);
  g_assert_no_error (error);
  g_assert_true (changed);
  g_assert_true (g_str_has_prefix (merged, "[x]\na = 1\n\n[y]\nb = 2\n"));
  g_assert_false (contains (merged, "node"));
  g_assert_false (contains (merged, "srv.js"));
  g_assert_false (contains (merged, "cwd"));
  g_assert_false (contains (merged, "enabled = false"));
  g_assert_false (contains (merged, "A = "));
  g_assert_cmpint (count (merged, "[mcp_servers.gaimp]"), ==, 1);

  command = gimp_agent_toml_get_command (merged, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (command, ==, SHIM);
  g_free (command);

  again = gimp_agent_toml_merge (merged, SHIM, NULL, &changed, &error);
  g_assert_no_error (error);
  g_assert_false (changed);
  g_assert_cmpstr (again, ==, merged);
  g_free (again);

  removed = gimp_agent_toml_remove (orig, &changed, &error);
  g_assert_null (removed);
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
  g_assert_true (contains (error->message, "node"));
  g_assert_false (changed);
  g_clear_error (&error);

  g_free (merged);
}

/* GAIMP's own entry: the user's env keys stay, a switched-off entry is
 * switched on, and re-connecting changes nothing.
 */
static void
test_toml_owned (void)
{
  const gchar *orig =
    "[mcp_servers.gaimp]\n"
    "command = \"/opt/old/bin/gaimp-mcp\"\n"
    "env = { FOO = \"bar\", GIMP3_DIRECTORY = \"/old\" }\n"
    "enabled = false\n";
  gchar       *merged;
  gchar       *again;
  gboolean     changed;
  GError      *error = NULL;

  merged = gimp_agent_toml_merge (orig, SHIM, "/new", &changed, &error);
  g_assert_no_error (error);
  g_assert_true (changed);
  g_assert_true (contains (merged,
                           "env = { FOO = \"bar\", "
                           "GIMP3_DIRECTORY = \"/new\" }\n"));
  g_assert_true (contains (merged, "enabled = true\n"));
  g_assert_false (contains (merged, "enabled = false"));

  again = gimp_agent_toml_merge (merged, SHIM, "/new", &changed, &error);
  g_assert_no_error (error);
  g_assert_false (changed);
  g_assert_cmpstr (again, ==, merged);
  g_free (again);
  g_free (merged);

  /* An env without GIMP3_DIRECTORY gets it added. */
  merged = gimp_agent_toml_merge ("[mcp_servers.gaimp]\n"
                                  "command = \"" SHIM "\"\n"
                                  "env = { FOO = \"bar\" }\n",
                                  SHIM, "/d", &changed, &error);
  g_assert_no_error (error);
  g_assert_true (contains (merged,
                           "FOO = \"bar\""));
  g_assert_true (contains (merged, "GIMP3_DIRECTORY = \"/d\""));
  g_free (merged);

  /* Grok Build: no tool_timeout_sec, its default is longer. */
  merged = gimp_agent_toml_merge_full ("", SHIM, NULL,
                                       GIMP_AGENT_MERGE_NO_TOOL_TIMEOUT,
                                       &changed, &error);
  g_assert_no_error (error);
  g_assert_false (contains (merged, "tool_timeout_sec"));
  g_assert_true (contains (merged, "startup_timeout_sec"));
  g_free (merged);
}

/* An entry GAIMP wrote long ago, or one edited by hand, may keep its
 * variables in an [mcp_servers.gaimp.env] table.  Connect edits that
 * table, as the status promises, instead of refusing it.
 */
static void
test_toml_env_table (void)
{
  const gchar *orig =
    "[mcp_servers.gaimp]\n"
    "command = \"" SHIM "\"\n"
    "enabled = false\n"
    "\n"
    "[mcp_servers.gaimp.env]\n"
    "FOO = \"bar\"\n"
    "\n"
    "[other]\n"
    "x = 1\n";
  gchar       *merged;
  gchar       *again;
  gchar       *cleared;
  gboolean     changed;
  GError      *error = NULL;

  merged = gimp_agent_toml_merge (orig, SHIM, "/new", &changed, &error);
  g_assert_no_error (error);
  g_assert_true (changed);
  g_assert_true (contains (merged,
                           "[mcp_servers.gaimp.env]\n"
                           "FOO = \"bar\"\n"
                           "GIMP3_DIRECTORY = \"/new\"\n"));
  g_assert_true (contains (merged, "enabled = true\n"));
  g_assert_false (contains (merged, "env = {"));
  g_assert_true (contains (merged, "[other]\nx = 1\n"));

  again = gimp_agent_toml_merge (merged, SHIM, "/new", &changed, &error);
  g_assert_no_error (error);
  g_assert_false (changed);
  g_assert_cmpstr (again, ==, merged);
  g_free (again);

  /* A new directory replaces the old one in place. */
  again = gimp_agent_toml_merge (merged, SHIM, "/newer", &changed, &error);
  g_assert_no_error (error);
  g_assert_true (changed);
  g_assert_true (contains (again, "GIMP3_DIRECTORY = \"/newer\"\n"));
  g_assert_cmpint (count (again, "GIMP3_DIRECTORY"), ==, 1);
  g_free (again);

  /* No directory: the stale one goes, the user's variables stay. */
  cleared = gimp_agent_toml_merge (merged, SHIM, NULL, &changed, &error);
  g_assert_no_error (error);
  g_assert_true (changed);
  g_assert_false (contains (cleared, "GIMP3_DIRECTORY"));
  g_assert_true (contains (cleared,
                           "[mcp_servers.gaimp.env]\nFOO = \"bar\"\n"));
  g_free (cleared);
  g_free (merged);

  /* Status and Connect agree: the switched-off entry is GAIMP's. */
  {
    gchar *command = gimp_agent_toml_get_command (orig, &error);

    g_assert_no_error (error);
    g_assert_cmpstr (command, ==, SHIM);
    g_free (command);
  }

  /* env = { ... } as well as the table is ambiguous: refused. */
  merged = gimp_agent_toml_merge ("[mcp_servers.gaimp]\n"
                                  "command = \"" SHIM "\"\n"
                                  "env = { A = \"1\" }\n"
                                  "[mcp_servers.gaimp.env]\n"
                                  "B = \"2\"\n",
                                  SHIM, "/d", &changed, &error);
  g_assert_null (merged);
  g_assert_nonnull (error);
  g_clear_error (&error);

  /* A non-string GIMP3_DIRECTORY is not guessed at. */
  merged = gimp_agent_toml_merge ("[mcp_servers.gaimp]\n"
                                  "command = \"" SHIM "\"\n"
                                  "[mcp_servers.gaimp.env]\n"
                                  "GIMP3_DIRECTORY = 3\n",
                                  SHIM, "/d", &changed, &error);
  g_assert_null (merged);
  g_assert_nonnull (error);
  g_clear_error (&error);

  /* An inline env also loses a stale GIMP3_DIRECTORY. */
  merged = gimp_agent_toml_merge ("[mcp_servers.gaimp]\n"
                                  "command = \"" SHIM "\"\n"
                                  "env = { FOO = \"bar\", "
                                  "GIMP3_DIRECTORY = \"/old\" }\n",
                                  SHIM, NULL, &changed, &error);
  g_assert_no_error (error);
  g_assert_true (changed);
  g_assert_false (contains (merged, "GIMP3_DIRECTORY"));
  g_assert_true (contains (merged, "FOO = \"bar\""));
  g_free (merged);

  /* Someone else's entry with an env table is rebuilt without it. */
  merged = gimp_agent_toml_merge ("[mcp_servers.gaimp]\n"
                                  "command = \"/usr/bin/other\"\n"
                                  "[mcp_servers.gaimp.env]\n"
                                  "B = \"2\"\n",
                                  SHIM, "/d", &changed, &error);
  g_assert_no_error (error);
  g_assert_false (contains (merged, "[mcp_servers.gaimp.env]"));
  g_assert_false (contains (merged, "B = "));
  g_assert_true (contains (merged, "GIMP3_DIRECTORY = \"/d\""));
  g_free (merged);
}

#define BOM "\xEF\xBB\xBF"

static void
test_bom (void)
{
  const gchar *toml = BOM "[a]\nb = 1\n";
  const gchar *json = BOM "{\r\n  \"a\": 1\r\n}\r\n";
  gchar       *merged;
  gchar       *removed;
  gchar       *command;
  gboolean     changed;
  GError      *error = NULL;

  merged = gimp_agent_toml_merge (toml, SHIM, NULL, &changed, &error);
  g_assert_no_error (error);
  g_assert_true (g_str_has_prefix (merged, BOM "[a]\n"));
  g_assert_cmpint (count (merged, BOM), ==, 1);
  command = gimp_agent_toml_get_command (merged, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (command, ==, SHIM);
  g_free (command);
  removed = gimp_agent_toml_remove (merged, &changed, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (removed, ==, toml);
  g_free (removed);
  g_free (merged);

  merged = gimp_agent_json_merge (json, SHIM, NULL, &changed, &error);
  g_assert_no_error (error);
  g_assert_true (g_str_has_prefix (merged, BOM "{\r\n  \"a\": 1,"));
  g_assert_cmpint (count (merged, BOM), ==, 1);
  command = gimp_agent_json_get_command (merged, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (command, ==, SHIM);
  g_free (command);
  g_assert_true (gimp_agent_json_check (merged + 3, -1, &error));
  g_assert_no_error (error);
  g_free (merged);
}


/*  JSON  */

static JsonObject *
parse_object (const gchar *text,
              JsonParser **parser)
{
  GError *error = NULL;

  *parser = json_parser_new ();
  json_parser_load_from_data (*parser, text, -1, &error);
  g_assert_no_error (error);

  return json_node_get_object (json_parser_get_root (*parser));
}

static void
test_json_merge_antigravity (void)
{
  gchar      *orig = fixture ("antigravity-mcp_config.json");
  gchar      *merged;
  gchar      *again;
  gchar      *removed;
  gchar      *command;
  gboolean    changed;
  GError     *error = NULL;
  JsonParser *p_orig;
  JsonParser *p_new;
  JsonObject *o_orig;
  JsonObject *o_new;
  JsonObject *gaimp;

  /* An entry without a command (remote) still counts as an entry. */
  command = gimp_agent_json_get_command (orig, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (command, ==, "");
  g_free (command);

  merged = gimp_agent_json_merge (orig, SHIM, NULL, &changed, &error);
  g_assert_no_error (error);
  g_assert_true (changed);
  g_assert_true (g_str_has_suffix (merged, "}\n"));

  o_orig = parse_object (orig, &p_orig);
  o_new  = parse_object (merged, &p_new);

  /* The other server is untouched. */
  g_assert_true (json_node_equal (
    json_object_get_member (json_object_get_object_member (o_orig,
                                                           "mcpServers"),
                            "github"),
    json_object_get_member (json_object_get_object_member (o_new,
                                                           "mcpServers"),
                            "github")));

  gaimp = json_object_get_object_member (
            json_object_get_object_member (o_new, "mcpServers"), "gaimp");
  g_assert_cmpstr (json_object_get_string_member (gaimp, "command"), ==,
                   SHIM);
  g_assert_cmpint (json_array_get_length (
                     json_object_get_array_member (gaimp, "args")), ==, 0);
  g_assert_false (json_object_has_member (gaimp, "serverUrl"));
  /* The entry was not GAIMP's: it is rebuilt with GAIMP's keys only. */
  g_assert_false (json_object_has_member (gaimp, "disabled"));

  /* Disconnect does not remove an entry GAIMP did not write. */
  removed = gimp_agent_json_remove (orig, &changed, &error);
  g_assert_null (removed);
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
  g_assert_false (changed);
  g_clear_error (&error);

  command = gimp_agent_json_get_command (merged, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (command, ==, SHIM);
  g_free (command);

  again = gimp_agent_json_merge (merged, SHIM, NULL, &changed, &error);
  g_assert_no_error (error);
  g_assert_false (changed);
  g_assert_cmpstr (again, ==, merged);
  g_free (again);

  removed = gimp_agent_json_remove (merged, &changed, &error);
  g_assert_no_error (error);
  g_assert_true (changed);
  g_assert_false (contains (removed, "gaimp"));
  g_assert_true (contains (removed, "github-mcp-server"));

  g_free (removed);
  g_object_unref (p_orig);
  g_object_unref (p_new);
  g_free (merged);
  g_free (orig);
}

static void
test_json_merge_gemini (void)
{
  gchar      *orig = fixture ("gemini-settings.json");
  gchar      *merged;
  gboolean    changed;
  GError     *error = NULL;
  JsonParser *parser;
  JsonObject *root;
  GList      *members;
  JsonObject *gaimp;

  merged = gimp_agent_json_merge (orig, SHIM, "/cfg", &changed, &error);
  g_assert_no_error (error);
  g_assert_true (changed);

  root    = parse_object (merged, &parser);
  members = json_object_get_members (root);

  /* Every setting stays, in its order. */
  g_assert_cmpint (g_list_length (members), ==, 4);
  g_assert_cmpstr (g_list_nth_data (members, 0), ==, "theme");
  g_assert_cmpstr (g_list_nth_data (members, 1), ==, "general");
  g_assert_cmpstr (g_list_nth_data (members, 2), ==, "mcpServers");
  g_assert_cmpstr (g_list_nth_data (members, 3), ==, "ui");
  g_list_free (members);

  g_assert_true (json_object_get_boolean_member (
                   json_object_get_object_member (root, "general"),
                   "vimMode"));
  g_assert_true (json_object_has_member (
                   json_object_get_object_member (root, "mcpServers"), "fs"));

  gaimp = json_object_get_object_member (
            json_object_get_object_member (root, "mcpServers"), "gaimp");
  g_assert_cmpstr (json_object_get_string_member (
                     json_object_get_object_member (gaimp, "env"),
                     "GIMP3_DIRECTORY"), ==, "/cfg");

  g_object_unref (parser);
  g_free (merged);

  /* An empty file becomes a new object. */
  merged = gimp_agent_json_merge ("  \n", SHIM, NULL, &changed, &error);
  g_assert_no_error (error);
  g_assert_true (changed);
  g_assert_true (contains (merged, "\"mcpServers\""));
  g_free (merged);

  g_free (orig);
}

/* Only mcpServers.gaimp changes: everything else keeps its bytes. */
static void
test_json_splice (void)
{
  const gchar *orig =
    "{\n"
    "    \"n\": 0.1,\n"
    "    \"e\": 1e3,\n"
    "    \"s\": \"\\u2028\\u00e9 \\/\",\n"
    "    \"mcpServers\": {\n"
    "        \"other\": {\"command\": \"x\", \"t\": 1.50}\n"
    "    }\n"
    "}\n";
  const gchar *keep =
    "{\n"
    "    \"n\": 0.1,\n"
    "    \"e\": 1e3,\n"
    "    \"s\": \"\\u2028\\u00e9 \\/\",\n"
    "    \"mcpServers\": {\n"
    "        \"other\": {\"command\": \"x\", \"t\": 1.50},\n"
    "        \"gaimp\": {\n"
    "            \"command\": ";
  gchar       *merged;
  gchar       *again;
  gchar       *removed;
  gboolean     changed;
  GError      *error = NULL;

  merged = gimp_agent_json_merge (orig, SHIM, NULL, &changed, &error);
  g_assert_no_error (error);
  g_assert_true (changed);
  if (! g_str_has_prefix (merged, keep))
    g_test_message ("%s", merged);
  g_assert_true (g_str_has_prefix (merged, keep));
  g_assert_true (g_str_has_suffix (merged, "\n    }\n}\n"));
  g_assert_true (gimp_agent_json_check (merged, -1, &error));
  g_assert_no_error (error);

  again = gimp_agent_json_merge (merged, SHIM, NULL, &changed, &error);
  g_assert_no_error (error);
  g_assert_false (changed);
  g_assert_cmpstr (again, ==, merged);
  g_free (again);

  removed = gimp_agent_json_remove (merged, &changed, &error);
  g_assert_no_error (error);
  g_assert_true (changed);
  g_assert_cmpstr (removed, ==, orig);
  g_free (removed);
  g_free (merged);

  /* No mcpServers yet, tab indent: it is added in the file's style. */
  orig = "{\n\t\"theme\": \"dark\",\n\t\"x\": [1.0, 2e-3]\n}\n";
  merged = gimp_agent_json_merge (orig, SHIM, NULL, &changed, &error);
  g_assert_no_error (error);
  g_assert_true (g_str_has_prefix (merged,
                                   "{\n\t\"theme\": \"dark\",\n"
                                   "\t\"x\": [1.0, 2e-3],\n"
                                   "\t\"mcpServers\": {\n"
                                   "\t\t\"gaimp\": {\n"));
  g_assert_true (gimp_agent_json_check (merged, -1, &error));
  g_assert_no_error (error);
  g_free (merged);

  /* An empty mcpServers, compact. */
  orig = "{\"a\":1,\"mcpServers\":{}}";
  merged = gimp_agent_json_merge (orig, SHIM, NULL, &changed, &error);
  g_assert_no_error (error);
  g_assert_true (g_str_has_prefix (merged, "{\"a\":1,\"mcpServers\":{"));
  g_assert_true (gimp_agent_json_check (merged, -1, &error));
  g_assert_no_error (error);
  removed = gimp_agent_json_remove (merged, &changed, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (removed, ==, orig);
  g_free (removed);
  g_free (merged);

  /* gaimp first of two: removing it keeps the other one intact. */
  orig = "{\"mcpServers\": {\"gaimp\": {\"command\": \"" SHIM "\"}, "
         "\"b\": {\"command\": \"y\"}}}";
  removed = gimp_agent_json_remove (orig, &changed, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (removed, ==,
                   "{\"mcpServers\": {\"b\": {\"command\": \"y\"}}}");
  g_free (removed);
}

static void
test_json_ownership (void)
{
  const gchar *foreign =
    "{\"mcpServers\": {\"gaimp\": {\"command\": \"node\", "
    "\"args\": [\"s.js\"], \"cwd\": \"/w\", \"disabled\": true}}}";
  const gchar *owned =
    "{\"mcpServers\": {\"gaimp\": {\"command\": \"/opt/old/gaimp-mcp\", "
    "\"args\": [], \"env\": {\"FOO\": \"bar\"}, \"disabled\": true, "
    "\"timeout\": 9}}}";
  gchar       *merged;
  gchar       *again;
  gchar       *command;
  gboolean     changed;
  gboolean     disabled;
  GError      *error = NULL;
  JsonParser  *parser;
  JsonObject  *gaimp;
  JsonObject  *env;

  merged = gimp_agent_json_merge (foreign, SHIM, NULL, &changed, &error);
  g_assert_no_error (error);
  g_assert_true (changed);
  g_assert_false (contains (merged, "node"));
  g_assert_false (contains (merged, "cwd"));
  g_assert_false (contains (merged, "disabled"));
  command = gimp_agent_json_get_command (merged, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (command, ==, SHIM);
  g_free (command);
  g_free (merged);

  g_assert_null (gimp_agent_json_remove (foreign, &changed, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
  g_clear_error (&error);

  merged = gimp_agent_json_merge (owned, SHIM, "/d", &changed, &error);
  g_assert_no_error (error);
  g_assert_true (changed);
  gaimp = json_object_get_object_member (
            json_object_get_object_member (parse_object (merged, &parser),
                                           "mcpServers"), "gaimp");
  g_assert_cmpstr (json_object_get_string_member (gaimp, "command"), ==,
                   SHIM);
  g_assert_false (json_object_has_member (gaimp, "disabled") &&
                  json_object_get_boolean_member (gaimp, "disabled"));
  g_assert_cmpint (json_object_get_int_member (gaimp, "timeout"), ==, 9);
  env = json_object_get_object_member (gaimp, "env");
  g_assert_cmpstr (json_object_get_string_member (env, "FOO"), ==, "bar");
  g_assert_cmpstr (json_object_get_string_member (env, "GIMP3_DIRECTORY"),
                   ==, "/d");
  g_object_unref (parser);

  again = gimp_agent_json_merge (merged, SHIM, "/d", &changed, &error);
  g_assert_no_error (error);
  g_assert_false (changed);
  g_assert_cmpstr (again, ==, merged);
  g_free (again);
  g_free (merged);

  (void) disabled;
}

static void
test_json_fail_closed (void)
{
  const gchar *names[] = { "commented.json", "servers-not-object.json" };
  gint         i;

  for (i = 0; i < G_N_ELEMENTS (names); i++)
    {
      gchar    *text = fixture (names[i]);
      gchar    *out;
      gboolean  changed = TRUE;
      GError   *error   = NULL;

      g_test_message ("%s", names[i]);

      out = gimp_agent_json_merge (text, SHIM, NULL, &changed, &error);
      g_assert_null (out);
      g_assert_false (changed);
      g_assert_nonnull (error);
      g_clear_error (&error);

      out = gimp_agent_json_remove (text, &changed, &error);
      g_assert_null (out);
      g_assert_nonnull (error);
      g_clear_error (&error);

      g_free (text);
    }

  {
    gchar  *out;
    GError *error = NULL;
    gboolean changed;

    out = gimp_agent_json_merge ("[1, 2]", SHIM, NULL, &changed, &error);
    g_assert_null (out);
    g_assert_nonnull (error);
    g_clear_error (&error);

    out = gimp_agent_json_merge ("{\"a\": 1, \"a\": 2}", SHIM, NULL,
                                 &changed, &error);
    g_assert_null (out);
    g_assert_nonnull (error);
    g_clear_error (&error);
  }
}

static void
test_diff (void)
{
  gchar *diff;

  diff = gimp_agent_text_diff ("a\nb\nc\n", "a\nB\nb2\nc\n");
  g_assert_cmpstr (diff, ==, "@@ line 2 @@\n-b\n+B\n+b2\n");
  g_free (diff);

  diff = gimp_agent_text_diff ("same\n", "same\n");
  g_assert_cmpstr (diff, ==, "");
  g_free (diff);

  diff = gimp_agent_text_diff (NULL, "new\n");
  g_assert_cmpstr (diff, ==, "@@ line 1 @@\n+new\n");
  g_free (diff);
}


/*  Files and status, under a temporary HOME  */

typedef struct
{
  gchar               *dir;
  gchar               *home;
  gchar               *bin;
  GimpAgentConnectEnv *env;
} Home;

static void
home_setup (Home          *h,
            gconstpointer  data)
{
  GError *error = NULL;

  h->dir = g_dir_make_tmp ("gaimp-connect-test-XXXXXX", &error);
  g_assert_no_error (error);

  h->home = g_build_filename (h->dir, "home", NULL);
  h->bin  = g_build_filename (h->dir, "bin", NULL);
  g_assert_cmpint (g_mkdir (h->home, 0700), ==, 0);
  g_assert_cmpint (g_mkdir (h->bin, 0700), ==, 0);

  h->env       = gimp_agent_connect_env_new (SHIM);
  g_free (h->env->home);
  g_free (h->env->path);
  g_clear_pointer (&h->env->codex_home, g_free);
  g_clear_pointer (&h->env->claude_config_dir, g_free);
  g_clear_pointer (&h->env->gimp3_directory, g_free);
  h->env->home = g_strdup (h->home);
  /* /bin for the fake clients' sh. */
  h->env->path = g_strconcat (h->bin, G_SEARCHPATH_SEPARATOR_S "/bin", NULL);
  /* No real ~/.local/bin or /usr/local/bin in the tests. */
  g_clear_pointer (&h->env->fallback_path, g_free);
}

static void
remove_tree (const gchar *path)
{
  GDir        *dir = g_dir_open (path, 0, NULL);
  const gchar *name;

  if (dir)
    {
      while ((name = g_dir_read_name (dir)))
        {
          gchar *child = g_build_filename (path, name, NULL);

          if (g_file_test (child, G_FILE_TEST_IS_DIR) &&
              ! g_file_test (child, G_FILE_TEST_IS_SYMLINK))
            remove_tree (child);
          else
            g_unlink (child);

          g_free (child);
        }

      g_dir_close (dir);
    }

  g_rmdir (path);
}

static void
home_teardown (Home          *h,
               gconstpointer  data)
{
  remove_tree (h->dir);

  gimp_agent_connect_env_free (h->env);
  g_free (h->dir);
  g_free (h->home);
  g_free (h->bin);
}

static void
write_file (const gchar *path,
            const gchar *contents,
            gint         mode)
{
  gchar  *dir   = g_path_get_dirname (path);
  GError *error = NULL;

  g_assert_cmpint (g_mkdir_with_parents (dir, 0700), ==, 0);
  g_file_set_contents_full (path, contents, -1,
                            G_FILE_SET_CONTENTS_NONE, mode, &error);
  g_assert_no_error (error);
  g_free (dir);
}

static gchar *
read_file (const gchar *path)
{
  gchar  *text  = NULL;
  GError *error = NULL;

  g_file_get_contents (path, &text, NULL, &error);
  g_assert_no_error (error);

  return text;
}

#ifndef G_OS_WIN32
static gint
file_mode (const gchar *path)
{
  GStatBuf st;

  g_assert_cmpint (g_lstat (path, &st), ==, 0);

  return st.st_mode & 0777;
}
#endif

static void
add_program (Home        *h,
             const gchar *name,
             const gchar *script)
{
  gchar *path = g_build_filename (h->bin, name, NULL);

  write_file (path, script, 0755);
  g_free (path);
}

static GimpAgentClientState
state_of (Home            *h,
          GimpAgentClient  client)
{
  GimpAgentClientStatus *status = gimp_agent_client_status (client, h->env);
  GimpAgentClientState   state  = status->state;

  if (state == GIMP_AGENT_CLIENT_UNREADABLE)
    g_test_message ("%s: %s", gimp_agent_client_id (client), status->problem);

  gimp_agent_client_status_free (status);

  return state;
}

static void
test_status_detection (Home          *h,
                       gconstpointer  data)
{
  GimpAgentClient c;
  gchar          *path;

  for (c = 0; c < GIMP_AGENT_N_CLIENTS; c++)
    g_assert_cmpint (state_of (h, c), ==,
                     gimp_agent_client_method (c) == GIMP_AGENT_CONNECT_SNIPPET ?
                     GIMP_AGENT_CLIENT_REMOTE_ONLY :
                     GIMP_AGENT_CLIENT_NOT_FOUND);

  /* Found by program... */
  add_program (h, "codex", "#!/bin/sh\nexit 0\n");
  g_assert_cmpint (state_of (h, GIMP_AGENT_CLIENT_CODEX), ==,
                   GIMP_AGENT_CLIENT_AVAILABLE);

  /* ...or by its config folder. */
  path = g_build_filename (h->home, ".grok", NULL);
  g_assert_cmpint (g_mkdir (path, 0700), ==, 0);
  g_free (path);
  g_assert_cmpint (state_of (h, GIMP_AGENT_CLIENT_GROK_BUILD), ==,
                   GIMP_AGENT_CLIENT_AVAILABLE);

  /* ~/.gemini alone (made by Antigravity too) is not Gemini CLI. */
  path = g_build_filename (h->home, ".gemini", "antigravity", NULL);
  g_assert_cmpint (g_mkdir_with_parents (path, 0700), ==, 0);
  g_free (path);
  g_assert_cmpint (state_of (h, GIMP_AGENT_CLIENT_GEMINI_CLI), ==,
                   GIMP_AGENT_CLIENT_NOT_FOUND);
  g_assert_cmpint (state_of (h, GIMP_AGENT_CLIENT_ANTIGRAVITY), ==,
                   GIMP_AGENT_CLIENT_AVAILABLE);

  /* Antigravity: the legacy folder while it is the only one... */
  path = gimp_agent_client_config_path (GIMP_AGENT_CLIENT_ANTIGRAVITY,
                                        h->env);
  g_assert_true (g_str_has_suffix (path, "/.gemini/antigravity/mcp_config.json"));
  g_free (path);

  /* ...the current one once it exists. */
  path = g_build_filename (h->home, ".gemini", "config", NULL);
  g_assert_cmpint (g_mkdir (path, 0700), ==, 0);
  g_free (path);
  path = gimp_agent_client_config_path (GIMP_AGENT_CLIENT_ANTIGRAVITY,
                                        h->env);
  g_assert_true (g_str_has_suffix (path, "/.gemini/config/mcp_config.json"));
  g_free (path);

  /* CODEX_HOME moves the Codex config. */
  h->env->codex_home = g_build_filename (h->dir, "codex-home", NULL);
  path = gimp_agent_client_config_path (GIMP_AGENT_CLIENT_CODEX, h->env);
  g_assert_true (g_str_has_prefix (path, h->env->codex_home));
  g_assert_true (g_str_has_suffix (path, "/config.toml"));
  g_free (path);

  /* Entries: this gaimp-mcp, another one, unreadable. */
  path = gimp_agent_client_config_path (GIMP_AGENT_CLIENT_CODEX, h->env);
  write_file (path, "[mcp_servers.gaimp]\ncommand = \"" SHIM "\"\n", 0600);
  g_assert_cmpint (state_of (h, GIMP_AGENT_CLIENT_CODEX), ==,
                   GIMP_AGENT_CLIENT_CONNECTED);
  write_file (path, "[mcp_servers.gaimp]\ncommand = \"gaimp-mcp\"\n", 0600);
  g_assert_cmpint (state_of (h, GIMP_AGENT_CLIENT_CODEX), ==,
                   GIMP_AGENT_CLIENT_OTHER);
  /* This gaimp-mcp, but switched off: not connected. */
  write_file (path, "[mcp_servers.gaimp]\ncommand = \"" SHIM "\"\n"
              "enabled = false\n", 0600);
  {
    GimpAgentClientStatus *status;

    status = gimp_agent_client_status (GIMP_AGENT_CLIENT_CODEX, h->env);
    g_assert_cmpint (status->state, ==, GIMP_AGENT_CLIENT_OTHER);
    g_assert_true (status->disabled);
    g_assert_false (status->foreign);
    gimp_agent_client_status_free (status);

    write_file (path, "[mcp_servers.gaimp]\ncommand = \"node\"\n", 0600);
    status = gimp_agent_client_status (GIMP_AGENT_CLIENT_CODEX, h->env);
    g_assert_cmpint (status->state, ==, GIMP_AGENT_CLIENT_OTHER);
    g_assert_true (status->foreign);
    gimp_agent_client_status_free (status);
  }
  write_file (path, "[mcp_servers]\ngaimp = {}\n", 0600);
  g_assert_cmpint (state_of (h, GIMP_AGENT_CLIENT_CODEX), ==,
                   GIMP_AGENT_CLIENT_UNREADABLE);
  g_free (path);

  /* Claude Code: ~/.claude.json. */
  add_program (h, "claude", "#!/bin/sh\nexit 0\n");
  g_assert_cmpint (state_of (h, GIMP_AGENT_CLIENT_CLAUDE_CODE), ==,
                   GIMP_AGENT_CLIENT_AVAILABLE);
  path = g_build_filename (h->home, ".claude.json", NULL);
  write_file (path,
              "{\"numStartups\": 3, \"mcpServers\": {\"gaimp\": "
              "{\"type\": \"stdio\", \"command\": \"" SHIM "\", "
              "\"args\": [], \"env\": {}}}}",
              0600);
  g_assert_cmpint (state_of (h, GIMP_AGENT_CLIENT_CLAUDE_CODE), ==,
                   GIMP_AGENT_CLIENT_CONNECTED);
  g_free (path);
}

static void
test_file_apply (Home          *h,
                 gconstpointer  data)
{
  GimpAgentConfigChange *change;
  GError                *error  = NULL;
  gchar                 *backup = NULL;
  gchar                 *orig   = fixture ("codex-config.toml");
  gchar                 *path;
  gchar                 *bak;
  gchar                 *text;

  path = gimp_agent_client_config_path (GIMP_AGENT_CLIENT_CODEX, h->env);
  write_file (path, orig, 0644);

  change = gimp_agent_config_change_plan (GIMP_AGENT_CLIENT_CODEX, h->env,
                                          TRUE, &error);
  g_assert_no_error (error);
  g_assert_true (change->changed);
  g_assert_cmpstr (change->old_text, ==, orig);

  /* Nothing is written by planning. */
  text = read_file (path);
  g_assert_cmpstr (text, ==, orig);
  g_free (text);

  g_assert_true (gimp_agent_config_change_apply (change, &backup, &error));
  g_assert_no_error (error);
  gimp_agent_config_change_free (change);

  bak = g_strconcat (path, GIMP_AGENT_CONNECT_BACKUP_SUFFIX, NULL);
  g_assert_cmpstr (backup, ==, bak);
  text = read_file (bak);
  g_assert_cmpstr (text, ==, orig);
  g_free (text);
  text = read_file (path);
  g_assert_true (g_str_has_prefix (text, orig));
  g_assert_true (contains (text, "[mcp_servers.gaimp]"));
  g_free (text);
#ifndef G_OS_WIN32
  g_assert_cmpint (file_mode (bak), ==, 0600);
  g_assert_cmpint (file_mode (path), ==, 0644);
#endif
  g_clear_pointer (&backup, g_free);

  /* Connecting again changes nothing and writes nothing. */
  change = gimp_agent_config_change_plan (GIMP_AGENT_CLIENT_CODEX, h->env,
                                          TRUE, &error);
  g_assert_no_error (error);
  g_assert_false (change->changed);
  g_assert_true (gimp_agent_config_change_apply (change, &backup, &error));
  g_assert_null (backup);
  gimp_agent_config_change_free (change);

  /* Disconnecting makes a new .bak and keeps the first as .bak.1. */
  {
    gchar *connected = read_file (path);
    gchar *older     = g_strconcat (bak, ".1", NULL);

    change = gimp_agent_config_change_plan (GIMP_AGENT_CLIENT_CODEX, h->env,
                                            FALSE, &error);
    g_assert_no_error (error);
    g_assert_true (change->changed);
    g_assert_true (gimp_agent_config_change_apply (change, &backup, &error));
    g_assert_no_error (error);
    gimp_agent_config_change_free (change);

    text = read_file (bak);
    g_assert_cmpstr (text, ==, connected);
    g_free (text);
    text = read_file (older);
    g_assert_cmpstr (text, ==, orig);
    g_free (text);
    text = read_file (path);
    g_assert_cmpstr (text, ==, orig);
    g_free (text);

    /* Back to the connected state for the checks below. */
    write_file (path, connected, 0644);
    g_unlink (older);
    g_clear_pointer (&backup, g_free);
    g_free (older);
    g_free (connected);
  }

  /* A file changed after planning is not overwritten. */
  change = gimp_agent_config_change_plan (GIMP_AGENT_CLIENT_CODEX, h->env,
                                          FALSE, &error);
  g_assert_no_error (error);
  g_assert_true (change->changed);
  write_file (path, "# edited meanwhile\n", 0644);
  g_assert_false (gimp_agent_config_change_apply (change, &backup, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_WOULD_MERGE);
  g_clear_error (&error);
  gimp_agent_config_change_free (change);
  text = read_file (path);
  g_assert_cmpstr (text, ==, "# edited meanwhile\n");
  g_free (text);

#ifndef G_OS_WIN32
  /* A symlinked config is never edited through the link. */
  {
    gchar *target = g_build_filename (h->dir, "elsewhere.toml", NULL);

    write_file (target, "x = 1\n", 0644);
    g_unlink (path);
    g_assert_cmpint (symlink (target, path), ==, 0);

    change = gimp_agent_config_change_plan (GIMP_AGENT_CLIENT_CODEX, h->env,
                                            TRUE, &error);
    g_assert_null (change);
    g_assert_nonnull (error);
    g_clear_error (&error);

    text = read_file (target);
    g_assert_cmpstr (text, ==, "x = 1\n");
    g_free (text);
    g_free (target);
  }

  /* A config that does not exist yet: created 0600, in a 0700 folder,
   * no backup.
   */
  {
    gchar *grok = gimp_agent_client_config_path (GIMP_AGENT_CLIENT_GROK_BUILD,
                                                 h->env);
    gchar *dir  = g_path_get_dirname (grok);

    change = gimp_agent_config_change_plan (GIMP_AGENT_CLIENT_GROK_BUILD,
                                            h->env, TRUE, &error);
    g_assert_no_error (error);
    g_assert_null (change->old_text);
    g_assert_true (gimp_agent_config_change_apply (change, &backup, &error));
    g_assert_no_error (error);
    g_assert_null (backup);
    gimp_agent_config_change_free (change);

    g_assert_cmpint (file_mode (grok), ==, 0600);
    g_assert_cmpint (file_mode (dir), ==, 0700);
    g_assert_cmpint (state_of (h, GIMP_AGENT_CLIENT_GROK_BUILD), ==,
                     GIMP_AGENT_CLIENT_CONNECTED);

    g_free (dir);
    g_free (grok);
  }

  /* Gemini CLI JSON round trip through the files. */
  {
    gchar *gemini = gimp_agent_client_config_path (GIMP_AGENT_CLIENT_GEMINI_CLI,
                                                   h->env);
    gchar *settings = fixture ("gemini-settings.json");

    write_file (gemini, settings, 0600);
    change = gimp_agent_config_change_plan (GIMP_AGENT_CLIENT_GEMINI_CLI,
                                            h->env, TRUE, &error);
    g_assert_no_error (error);
    g_assert_true (gimp_agent_config_change_apply (change, NULL, &error));
    gimp_agent_config_change_free (change);
    g_assert_cmpint (state_of (h, GIMP_AGENT_CLIENT_GEMINI_CLI), ==,
                     GIMP_AGENT_CLIENT_CONNECTED);

    change = gimp_agent_config_change_plan (GIMP_AGENT_CLIENT_GEMINI_CLI,
                                            h->env, FALSE, &error);
    g_assert_no_error (error);
    g_assert_true (gimp_agent_config_change_apply (change, NULL, &error));
    gimp_agent_config_change_free (change);
    g_assert_cmpint (state_of (h, GIMP_AGENT_CLIENT_GEMINI_CLI), ==,
                     GIMP_AGENT_CLIENT_AVAILABLE);

    g_free (settings);
    g_free (gemini);
  }
#endif

  /* Claude Code is not edited as a file. */
  change = gimp_agent_config_change_plan (GIMP_AGENT_CLIENT_CLAUDE_CODE,
                                          h->env, TRUE, &error);
  g_assert_null (change);
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
  g_clear_error (&error);

  g_free (bak);
  g_free (path);
  g_free (orig);
}

#ifndef G_OS_WIN32
/* A write that fails half way (disk full, file size limit) leaves the
 * config as it was.
 */
static void
test_file_apply_fails (Home          *h,
                       gconstpointer  data)
{
  GimpAgentConfigChange *change;
  GError                *error = NULL;
  GString               *big   = g_string_new ("# big config\n");
  gchar                 *path;
  gchar                 *text;
  GDir                  *dir;
  gchar                 *dirname;
  const gchar           *name;
  pid_t                  pid;
  gint                   status;

  path = gimp_agent_client_config_path (GIMP_AGENT_CLIENT_CODEX, h->env);

  while (big->len < 64 * 1024)
    g_string_append (big, "# padding padding padding padding padding\n");

  write_file (path, big->str, 0644);

  change = gimp_agent_config_change_plan (GIMP_AGENT_CLIENT_CODEX, h->env,
                                          TRUE, &error);
  g_assert_no_error (error);
  g_assert_true (change->changed);
  g_assert_cmpuint (strlen (change->new_text), >, big->len);

  pid = fork ();
  g_assert_cmpint (pid, >=, 0);

  if (pid == 0)
    {
      /* Room for the backup (as big as the old file), not for the
       * new contents.
       */
      struct rlimit limit = { big->len, big->len };

      signal (SIGXFSZ, SIG_IGN);

      if (setrlimit (RLIMIT_FSIZE, &limit) != 0)
        _exit (3);

      if (gimp_agent_config_change_apply (change, NULL, &error))
        _exit (1);

      _exit (error && error->domain == G_FILE_ERROR ? 0 : 2);
    }

  g_assert_cmpint (waitpid (pid, &status, 0), ==, pid);
  g_assert_true (WIFEXITED (status));
  g_assert_cmpint (WEXITSTATUS (status), ==, 0);

  text = read_file (path);
  g_assert_cmpstr (text, ==, big->str);
  g_free (text);
  g_assert_cmpint (file_mode (path), ==, 0644);

  /* No temporary file is left behind. */
  dirname = g_path_get_dirname (path);
  dir     = g_dir_open (dirname, 0, &error);
  g_assert_no_error (error);

  while ((name = g_dir_read_name (dir)))
    g_assert_null (strstr (name, "tmp"));

  g_dir_close (dir);
  g_free (dirname);

  gimp_agent_config_change_free (change);
  g_string_free (big, TRUE);
  g_free (path);
}
#endif


/*  Client commands  */

typedef struct
{
  GMainLoop *loop;
  gboolean   success;
  gchar     *output;
  GError    *error;
} RunResult;

static void
run_done (GObject      *source,
          GAsyncResult *result,
          gpointer      data)
{
  RunResult *r = data;

  r->success = gimp_agent_connect_run_finish (result, &r->output, &r->error);
  g_main_loop_quit (r->loop);
}

static gboolean
run_commands (Home       *h,
              gchar    ***commands,
              guint       timeout,
              gchar     **output,
              GError    **error)
{
  RunResult r = { 0, };

  r.loop = g_main_loop_new (NULL, FALSE);
  gimp_agent_connect_run_async (commands, h->env, timeout, NULL,
                                run_done, &r);
  g_main_loop_run (r.loop);
  g_main_loop_unref (r.loop);

  if (output)
    *output = r.output;
  else
    g_free (r.output);

  if (r.error)
    g_propagate_error (error, r.error);

  return r.success;
}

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

/* A CLI outside PATH (desktop launch without ~/.local/bin) is found in
 * the fallback folders, but only if nobody else could have put it there.
 */
static void
test_fallback_path (Home          *h,
                    gconstpointer  data)
{
  gchar                 *dir  = g_build_filename (h->dir, "local-bin", NULL);
  gchar                 *prog = g_build_filename (dir, "codex", NULL);
  gchar                 *log  = g_build_filename (h->dir, "path.log", NULL);
  gchar                 *script;
  GimpAgentClientStatus *status;
  gchar               ***commands;
  GError                *error = NULL;
  gchar                 *text;

  g_assert_cmpint (g_mkdir (dir, 0755), ==, 0);
  script = g_strdup_printf ("#!/bin/sh\necho \"$PATH\" > '%s'\n", log);
  write_file (prog, script, 0755);

  status = gimp_agent_client_status (GIMP_AGENT_CLIENT_CODEX, h->env);
  g_assert_null (status->program);
  gimp_agent_client_status_free (status);

  h->env->fallback_path = g_strconcat ("relative/bin" G_SEARCHPATH_SEPARATOR_S,
                                       dir, NULL);
  status = gimp_agent_client_status (GIMP_AGENT_CLIENT_CODEX, h->env);
  g_assert_cmpstr (status->program, ==, prog);
  gimp_agent_client_status_free (status);

  /* The child can see the fallback folders, too. */
  commands = (gchar **[]) { (gchar *[]) { prog, NULL }, NULL };
  g_assert_true (run_commands (h, commands, 10, NULL, &error));
  g_assert_no_error (error);
  text = read_file (log);
  g_assert_true (strstr (text, dir) != NULL);
  g_free (text);

  /* Group- or world-writable: not trusted. */
  g_assert_cmpint (g_chmod (prog, 0775), ==, 0);
  status = gimp_agent_client_status (GIMP_AGENT_CLIENT_CODEX, h->env);
  g_assert_null (status->program);
  gimp_agent_client_status_free (status);

  g_assert_cmpint (g_chmod (prog, 0755), ==, 0);
  g_assert_cmpint (g_chmod (dir, 0777), ==, 0);
  status = gimp_agent_client_status (GIMP_AGENT_CLIENT_CODEX, h->env);
  g_assert_null (status->program);
  gimp_agent_client_status_free (status);

  /* So that the teardown can remove it. */
  g_assert_cmpint (g_chmod (dir, 0755), ==, 0);
  g_free (prog);
  g_free (script);
  g_free (log);
  g_free (dir);
}

static void
test_claude_commands (Home          *h,
                      gconstpointer  data)
{
  GimpAgentClientStatus  *status;
  gchar                ***commands;
  gchar                  *shown;
  gchar                  *claude;
  gchar                  *log;
  gchar                  *text;
  gchar                  *output = NULL;
  GError                 *error  = NULL;

  /* Records its argv, one per line, in $HOME/argv.log. */
  add_program (h, "claude",
               "#!/bin/sh\n"
               "for a in \"$@\"; do printf '%s\\n' \"$a\"; done >> \"$HOME/argv.log\"\n"
               "echo added\n");
  claude = g_build_filename (h->bin, "claude", NULL);
  log    = g_build_filename (h->home, "argv.log", NULL);

  status = gimp_agent_client_status (GIMP_AGENT_CLIENT_CLAUDE_CODE, h->env);
  g_assert_cmpint (status->state, ==, GIMP_AGENT_CLIENT_AVAILABLE);
  g_assert_cmpstr (status->program, ==, claude);

  commands = gimp_agent_connect_commands (status, h->env, TRUE);
  g_assert_nonnull (commands[0]);
  g_assert_null (commands[1]);
  shown = gimp_agent_connect_commands_display (commands);
  g_assert_true (g_str_has_suffix (shown,
                                   "/claude mcp add --scope user gaimp -- "
                                   SHIM "\n"));
  g_free (shown);

  g_assert_true (run_commands (h, commands, 10, &output, &error));
  g_assert_no_error (error);
  g_assert_cmpstr (output, ==, "added\n");
  g_clear_pointer (&output, g_free);
  gimp_agent_connect_commands_free (commands);

  text = read_file (log);
  g_assert_cmpstr (text, ==,
                   "mcp\nadd\n--scope\nuser\ngaimp\n--\n" SHIM "\n");
  g_free (text);
  g_unlink (log);

  /* Nothing to disconnect without an entry. */
  commands = gimp_agent_connect_commands (status, h->env, FALSE);
  g_assert_null (commands[0]);
  gimp_agent_connect_commands_free (commands);
  gimp_agent_client_status_free (status);

  /* Someone else's gaimp entry: remove, then add (with GIMP3_DIRECTORY). */
  {
    gchar *json = g_build_filename (h->home, ".claude.json", NULL);

    write_file (json,
                "{\"mcpServers\": {\"gaimp\": {\"command\": \"old\"}}}", 0600);
    g_free (json);
  }
  h->env->gimp3_directory = g_strdup ("/tmp/cfg dir");

  status = gimp_agent_client_status (GIMP_AGENT_CLIENT_CLAUDE_CODE, h->env);
  g_assert_cmpint (status->state, ==, GIMP_AGENT_CLIENT_OTHER);

  commands = gimp_agent_connect_commands (status, h->env, TRUE);
  g_assert_nonnull (commands[0]);
  g_assert_nonnull (commands[1]);
  g_assert_null (commands[2]);
  g_assert_true (run_commands (h, commands, 10, NULL, &error));
  g_assert_no_error (error);
  gimp_agent_connect_commands_free (commands);

  text = read_file (log);
  g_assert_cmpstr (text, ==,
                   "mcp\nremove\n--scope\nuser\ngaimp\n"
                   "mcp\nadd\n--scope\nuser\ngaimp\n"
                   "--env\nGIMP3_DIRECTORY=/tmp/cfg dir\n--\n" SHIM "\n");
  g_free (text);
  g_unlink (log);

  /* ... but Disconnect leaves an entry GAIMP did not write alone. */
  g_assert_true (status->foreign);
  commands = gimp_agent_connect_commands (status, h->env, FALSE);
  g_assert_null (commands[0]);
  gimp_agent_connect_commands_free (commands);
  gimp_agent_client_status_free (status);

  /* Another GAIMP's gaimp-mcp is ours to remove. */
  {
    gchar *json = g_build_filename (h->home, ".claude.json", NULL);

    write_file (json,
                "{\"mcpServers\": {\"gaimp\": "
                "{\"command\": \"/opt/old/bin/gaimp-mcp\"}}}", 0600);
    g_free (json);
  }
  status = gimp_agent_client_status (GIMP_AGENT_CLIENT_CLAUDE_CODE, h->env);
  g_assert_cmpint (status->state, ==, GIMP_AGENT_CLIENT_OTHER);
  g_assert_false (status->foreign);
  commands = gimp_agent_connect_commands (status, h->env, FALSE);
  g_assert_nonnull (commands[0]);
  g_assert_null (commands[1]);
  g_assert_cmpstr (commands[0][2], ==, "remove");
  gimp_agent_connect_commands_free (commands);
  gimp_agent_client_status_free (status);

  /* A failing command: its stderr is the error, later ones do not run. */
  add_program (h, "claude",
               "#!/bin/sh\n"
               "echo \"$2\" >> \"$HOME/argv.log\"\n"
               "echo 'MCP server gaimp already exists' >&2\n"
               "exit 1\n");
  status = gimp_agent_client_status (GIMP_AGENT_CLIENT_CLAUDE_CODE, h->env);
  commands = gimp_agent_connect_commands (status, h->env, TRUE);
  g_assert_false (run_commands (h, commands, 10, NULL, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_FAILED);
  g_assert_true (contains (error->message, "already exists"));
  g_clear_error (&error);
  gimp_agent_connect_commands_free (commands);
  gimp_agent_client_status_free (status);

  text = read_file (log);
  g_assert_cmpstr (text, ==, "remove\n");
  g_free (text);

  /* A hanging command is stopped. */
  add_program (h, "claude", "#!/bin/sh\nexec sleep 30\n");
  status = gimp_agent_client_status (GIMP_AGENT_CLIENT_CLAUDE_CODE, h->env);
  commands = gimp_agent_connect_commands (status, h->env, FALSE);
  {
    gint64 start = g_get_monotonic_time ();

    g_assert_false (run_commands (h, commands, 1, NULL, &error));
    g_assert_error (error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
    g_assert_cmpint (g_get_monotonic_time () - start, <, 10 * G_USEC_PER_SEC);
    g_clear_error (&error);
  }
  gimp_agent_connect_commands_free (commands);
  gimp_agent_client_status_free (status);

  /* A grandchild that keeps stdout open, with the client ignoring
   * SIGTERM: the whole group is stopped, and GAIMP stops waiting.
   */
  {
    gchar  *pidfile = g_build_filename (h->dir, "grandchild.pid", NULL);
    gchar  *script  = g_strdup_printf ("#!/bin/sh\n"
                                       "trap '' TERM\n"
                                       "sleep 60 &\n"
                                       "echo $! > '%s'\n"
                                       "sleep 60\n", pidfile);
    gint64  start;
    gchar  *pid_text;
    gint    pid;
    gint    tries;

    add_program (h, "claude", script);
    status   = gimp_agent_client_status (GIMP_AGENT_CLIENT_CLAUDE_CODE,
                                         h->env);
    commands = gimp_agent_connect_commands (status, h->env, FALSE);
    start    = g_get_monotonic_time ();

    g_assert_false (run_commands (h, commands, 1, NULL, &error));
    g_assert_error (error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
    g_assert_cmpint (g_get_monotonic_time () - start, <,
                     4 * G_USEC_PER_SEC);
    g_clear_error (&error);

    /* And the grandchild is gone (SIGTERM reaches the whole group). */
    pid_text = read_file (pidfile);
    g_assert_nonnull (pid_text);
    pid = atoi (pid_text);
    g_assert_cmpint (pid, >, 1);
    for (tries = 0; tries < 50 && process_alive (pid); tries++)
      {
        /* The SIGKILL follow-up runs from the main loop. */
        while (g_main_context_iteration (NULL, FALSE));
        g_usleep (G_USEC_PER_SEC / 10);
      }
    g_assert_false (process_alive (pid));

    g_free (pid_text);
    g_free (script);
    g_free (pidfile);
    gimp_agent_connect_commands_free (commands);
    gimp_agent_client_status_free (status);
  }

  /* GAIMP's own Python and typelib paths are not passed on. */
  {
    gchar *envlog = g_build_filename (h->dir, "env.log", NULL);
    gchar *script = g_strdup_printf ("#!/bin/sh\n"
                                     "echo \"py=${PYTHONPATH-unset} "
                                     "gi=${GI_TYPELIB_PATH-unset} "
                                     "home=$HOME\" > '%s'\n", envlog);
    gchar *expect;

    g_setenv ("PYTHONPATH", "/opt/gaimp/lib/python", TRUE);
    g_setenv ("GI_TYPELIB_PATH", "/opt/gaimp/lib/girepository-1.0", TRUE);

    add_program (h, "claude", script);
    status   = gimp_agent_client_status (GIMP_AGENT_CLIENT_CLAUDE_CODE,
                                         h->env);
    commands = gimp_agent_connect_commands (status, h->env, TRUE);
    g_assert_true (run_commands (h, commands, 10, NULL, &error));
    g_assert_no_error (error);

    text   = read_file (envlog);
    expect = g_strdup_printf ("py=unset gi=unset home=%s\n", h->home);
    g_assert_cmpstr (text, ==, expect);

    g_unsetenv ("PYTHONPATH");
    g_unsetenv ("GI_TYPELIB_PATH");
    g_free (expect);
    g_free (text);
    g_free (script);
    g_free (envlog);
    gimp_agent_connect_commands_free (commands);
    gimp_agent_client_status_free (status);
  }

  g_free (log);
  g_free (claude);
}
#endif

static void
test_setup_text (Home          *h,
                 gconstpointer  data)
{
  GimpAgentClient c;

  for (c = 0; c < GIMP_AGENT_N_CLIENTS; c++)
    {
      gchar *text = gimp_agent_client_setup_text (c, h->env,
                                                  "http://127.0.0.1:39217/mcp",
                                                  "/cfg/gaimp-mcp/token");

      g_assert_nonnull (text);
      g_assert_cmpstr (text, !=, "");

      if (gimp_agent_client_method (c) == GIMP_AGENT_CONNECT_SNIPPET)
        {
          /* Where the token is, never the token. */
          g_assert_true (contains (text, "/cfg/gaimp-mcp/token"));
          g_assert_true (contains (text, "https://<your-tunnel-host>/mcp"));
        }
      else
        {
          g_assert_true (contains (text, SHIM));
          g_assert_true (contains (text, "mcp list"));
        }

      /* Codex needs a longer tool timeout than its 60 s default; Grok
       * Build's default is longer than GAIMP's would be.
       */
      if (c == GIMP_AGENT_CLIENT_CODEX)
        g_assert_true (contains (text, "tool_timeout_sec = 120\n"));
      if (c == GIMP_AGENT_CLIENT_GROK_BUILD)
        g_assert_false (contains (text, "tool_timeout_sec"));

      /* The xAI tool gets the whole header, "Bearer " exactly once. */
      if (c == GIMP_AGENT_CLIENT_XAI_API)
        {
          g_assert_false (contains (text, "authorization="));
          g_assert_true (contains (text,
                                   "extra_headers={\"Authorization\": "
                                   "\"Bearer \" + token}"));
          g_assert_cmpint (count (text, "\"Bearer \""), ==, 1);
        }

      g_free (text);
    }
}


gint
main (gint   argc,
      gchar *argv[])
{
  g_test_init (&argc, &argv, NULL);

  g_test_add_func ("/gaimp/agent-connect/toml/merge-new",
                   test_toml_merge_new);
  g_test_add_func ("/gaimp/agent-connect/toml/merge-existing",
                   test_toml_merge_existing);
  g_test_add_func ("/gaimp/agent-connect/toml/env-quoting",
                   test_toml_env_quoting);
  g_test_add_func ("/gaimp/agent-connect/toml/crlf",
                   test_toml_crlf);
  g_test_add_func ("/gaimp/agent-connect/toml/conflicts",
                   test_toml_conflicts);
  g_test_add_func ("/gaimp/agent-connect/json/merge-antigravity",
                   test_json_merge_antigravity);
  g_test_add_func ("/gaimp/agent-connect/json/merge-gemini",
                   test_json_merge_gemini);
  g_test_add_func ("/gaimp/agent-connect/toml/foreign", test_toml_foreign);
  g_test_add_func ("/gaimp/agent-connect/toml/env-table", test_toml_env_table);
  g_test_add_func ("/gaimp/agent-connect/toml/owned", test_toml_owned);
  g_test_add_func ("/gaimp/agent-connect/bom", test_bom);
  g_test_add_func ("/gaimp/agent-connect/json/splice", test_json_splice);
  g_test_add_func ("/gaimp/agent-connect/json/ownership",
                   test_json_ownership);
  g_test_add_func ("/gaimp/agent-connect/json/fail-closed",
                   test_json_fail_closed);
  g_test_add_func ("/gaimp/agent-connect/diff",
                   test_diff);

  g_test_add ("/gaimp/agent-connect/status", Home, NULL,
              home_setup, test_status_detection, home_teardown);
  g_test_add ("/gaimp/agent-connect/apply", Home, NULL,
              home_setup, test_file_apply, home_teardown);
#ifndef G_OS_WIN32
  g_test_add ("/gaimp/agent-connect/apply-fails", Home, NULL,
              home_setup, test_file_apply_fails, home_teardown);
  g_test_add ("/gaimp/agent-connect/claude-commands", Home, NULL,
              home_setup, test_claude_commands, home_teardown);
  g_test_add ("/gaimp/agent-connect/fallback-path", Home, NULL,
              home_setup, test_fallback_path, home_teardown);
#endif
  g_test_add ("/gaimp/agent-connect/setup-text", Home, NULL,
              home_setup, test_setup_text, home_teardown);

  return g_test_run ();
}
