/* GAIMP - AI-native image editor
 * Copyright (C) 2026 The GAIMP authors
 *
 * test-agent-bridge.c
 * Unit tests for app/widgets/gimpagentbridge.c: activity.jsonl parsing
 * and tailing, settings.json validation and saving, server.json.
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

#include <glib/gstdio.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>

#ifndef G_OS_WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "widgets/gimpagentbridge.h"


#define CALL_LINE \
  "{\"ts\": \"2026-12-22T18:03:00+0100\", \"client\": \"claude-code/2.1\", " \
  "\"session\": \"abcd1234\", \"tool\": \"image_list\", \"args\": {}, "      \
  "\"permission\": \"edit\", \"ok\": true, \"result\": [\"2 images\"], "     \
  "\"duration_ms\": 3.5}\n"


typedef struct
{
  gchar *dir;
  gchar *log;
} Fixture;

static void
fixture_setup (Fixture       *f,
               gconstpointer  data)
{
  GError *error = NULL;

  f->dir = g_dir_make_tmp ("gaimp-agent-test-XXXXXX", &error);
  g_assert_no_error (error);
  f->log = g_build_filename (f->dir, GIMP_AGENT_ACTIVITY_FILENAME, NULL);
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
fixture_teardown (Fixture       *f,
                  gconstpointer  data)
{
  remove_tree (f->dir);
  g_free (f->dir);
  g_free (f->log);
}

static void
append (const gchar *path,
        const gchar *text)
{
  FILE *fp = g_fopen (path, "ab");

  g_assert_nonnull (fp);
  g_assert_cmpint (fwrite (text, 1, strlen (text), fp), ==, strlen (text));
  fclose (fp);
}

static void
write_file (const gchar *path,
            const gchar *text)
{
  GError *error = NULL;

  g_file_set_contents (path, text, -1, &error);
  g_assert_no_error (error);
}

/* Empties the file in place: same inode, smaller size. */
static void
truncate_file (const gchar *path,
               const gchar *text)
{
  FILE *fp = g_fopen (path, "wb");

  g_assert_nonnull (fp);
  g_assert_cmpint (fwrite (text, 1, strlen (text), fp), ==, strlen (text));
  fclose (fp);
}

static GPtrArray *
poll_ok (GimpAgentLogReader *reader,
         gboolean           *more)
{
  GError    *error = NULL;
  GPtrArray *records;

  records = gimp_agent_log_reader_poll (reader, more, &error);
  g_assert_no_error (error);
  g_assert_nonnull (records);

  return records;
}

static const gchar *
record_tool (GPtrArray *records,
             guint      i)
{
  return ((GimpAgentRecord *) g_ptr_array_index (records, i))->tool;
}


/*  records  */

static void
test_record_call (void)
{
  GimpAgentRecord *record;
  gchar           *label;

  record = gimp_agent_record_parse (CALL_LINE, -1);
  g_assert_nonnull (record);

  g_assert_false (record->is_event);
  g_assert_true (record->ok);
  g_assert_cmpstr (record->tool, ==, "image_list");
  g_assert_cmpstr (record->client, ==, "claude-code/2.1");
  g_assert_cmpstr (record->args, ==, "{}");
  g_assert_cmpstr (record->result, ==, "2 images");
  g_assert_cmpstr (record->permission, ==, "edit");
  g_assert_null (record->undo_step);
  g_assert_cmpfloat (record->duration_ms, ==, 3.5);

  label = gimp_agent_record_time_label (record, "2026-12-22");
  g_assert_cmpstr (label, ==, "18:03:00");
  g_free (label);

  label = gimp_agent_record_time_label (record, "2026-12-23");
  g_assert_cmpstr (label, ==, "12-22 18:03:00");
  g_free (label);

  gimp_agent_record_free (record);
}

static void
test_record_error_and_undo (void)
{
  GimpAgentRecord *record;

  record = gimp_agent_record_parse (
    "{\"ts\": \"2026-12-22T18:03:01+0100\", \"client\": \"c\", "
    "\"tool\": \"layer_fill\", \"args\": {\"color\": \"#ff0000\"}, "
    "\"ok\": false, \"error\": \"needs\\nfull\\tpermission\", "
    "\"result\": [\"ignored\"], \"undo_step\": \"GAIMP: layer_fill\"}", -1);
  g_assert_nonnull (record);

  g_assert_false (record->ok);
  /* Control characters never reach the one-line view. */
  g_assert_cmpstr (record->result, ==, "needs full permission");
  g_assert_cmpstr (record->undo_step, ==, "GAIMP: layer_fill");
  g_assert_cmpstr (record->args, ==, "{\"color\":\"#ff0000\"}");
  g_assert_cmpfloat (record->duration_ms, <, 0.0);

  gimp_agent_record_free (record);
}

static void
test_record_event (void)
{
  GimpAgentRecord *record;

  record = gimp_agent_record_parse (
    "{\"ts\": \"2026-12-22T18:00:00+0100\", \"tool\": null, "
    "\"event\": \"started\", \"url\": \"http://127.0.0.1:39217/mcp\", "
    "\"warnings\": [\"a\", \"b\"]}", -1);
  g_assert_nonnull (record);

  g_assert_true (record->is_event);
  g_assert_cmpstr (record->tool, ==, "started");
  g_assert_cmpstr (record->args, ==, "http://127.0.0.1:39217/mcp");
  g_assert_cmpstr (record->result, ==, "2 warnings");

  gimp_agent_record_free (record);

  record = gimp_agent_record_parse (
    "{\"ts\": \"x\", \"event\": \"auth_failed\", \"peer\": \"127.0.0.1\"}",
    -1);
  g_assert_nonnull (record);
  g_assert_true (record->is_event);
  g_assert_cmpstr (record->client, ==, "127.0.0.1");
  g_assert_false (record->ok);
  gimp_agent_record_free (record);
}

static void
test_record_garbage (void)
{
  const gchar *blank[] = { "", "   \n", "\r\n" };
  const gchar *bad[]   = {
    "not json",
    "[1, 2, 3]",
    "{\"unrelated\": 1}",
    "{\"ts\": \"2026-12-22T18:03:00\", \"tool\": ",
    "\"just a string\"",
    "{\"tool\": \"x\", \"args\": {\"v\": NaN}}",
    "{\"tool\": \"x\"}{\"tool\": \"y\"}",
    "\377\376 binary",
  };
  guint i;

  for (i = 0; i < G_N_ELEMENTS (blank); i++)
    g_assert_null (gimp_agent_record_parse (blank[i], -1));

  /* Never dropped: an unreadable line is a visible, failed row. */
  for (i = 0; i < G_N_ELEMENTS (bad); i++)
    {
      GimpAgentRecord *record = gimp_agent_record_parse (bad[i], -1);

      g_test_message ("case %u: %s", i, bad[i]);
      g_assert_nonnull (record);
      g_assert_cmpstr (record->tool, ==, "unreadable entry");
      g_assert_false (record->ok);
      g_assert_false (record->is_event);
      g_assert_nonnull (record->result);
      g_assert_true (g_utf8_validate (record->result, -1, NULL));
      gimp_agent_record_free (record);
    }
}

static void
test_record_shorten (void)
{
  GimpAgentRecord *record;
  GString         *line = g_string_new ("{\"tool\": \"t\", \"error\": \"");
  guint            i;

  /* Multi-byte characters: the cut must land on a character boundary. */
  for (i = 0; i < 400; i++)
    g_string_append (line, "\303\251");
  g_string_append (line, "\", \"client\": \"\\u0001x\"}");

  record = gimp_agent_record_parse (line->str, line->len);
  g_assert_nonnull (record);

  g_assert_true (g_utf8_validate (record->result, -1, NULL));
  g_assert_cmpint (g_utf8_strlen (record->result, -1), ==, 160);
  g_assert_true (g_str_has_suffix (record->result, "\342\200\246"));
  g_assert_cmpstr (record->client, ==, "x");

  gimp_agent_record_free (record);
  g_string_free (line, TRUE);
}


/* Bidi, zero-width and C0/C1 controls must not reorder or hide what a
 * row shows, in any field.
 */
static void
test_record_display_controls (void)
{
  static const struct
  {
    const gchar *escaped; /* as JSON */
    const gchar *shown;
  }
  cases[] =
  {
    { "a\\u202eb",       "a\357\277\275b" }, /* RLO          */
    { "a\\u202ab",       "a\357\277\275b" }, /* LRE          */
    { "a\\u2066b",       "a\357\277\275b" }, /* LRI          */
    { "a\\u2069b",       "a\357\277\275b" }, /* PDI          */
    { "a\\u200eb",       "a\357\277\275b" }, /* LRM          */
    { "a\\u200fb",       "a\357\277\275b" }, /* RLM          */
    { "a\\u200bb",       "a\357\277\275b" }, /* ZWSP         */
    { "a\\u200db",       "a\357\277\275b" }, /* ZWJ          */
    { "a\\ufeffb",       "a\357\277\275b" }, /* BOM / ZWNBSP */
    { "a\\u061cb",       "a\357\277\275b" }, /* ALM          */
    { "a\\u007fb",       "a\357\277\275b" }, /* DEL          */
    { "a\\u0085b",       "a\357\277\275b" }, /* NEL (C1)     */
    { "a\\u009fb",       "a\357\277\275b" }, /* C1           */
    { "a\\u0007b",       "a b"            }, /* C0           */
    { "a\\nb",           "a b"            },
    { "a\\u2028b",       "a b"            }, /* LS           */
    { "\\u00e9t\\u00e9", "\303\251t\303\251" },
  };
  guint i;

  for (i = 0; i < G_N_ELEMENTS (cases); i++)
    {
      GimpAgentRecord *record;
      gchar           *line;

      line = g_strdup_printf ("{\"ts\": \"%s\", \"client\": \"%s\", "
                              "\"tool\": \"%s\", \"args\": {\"k\": \"%s\"}, "
                              "\"permission\": \"%s\", \"error\": \"%s\", "
                              "\"undo_step\": \"%s\"}",
                              cases[i].escaped, cases[i].escaped,
                              cases[i].escaped, cases[i].escaped,
                              cases[i].escaped, cases[i].escaped,
                              cases[i].escaped);
      record = gimp_agent_record_parse (line, -1);

      g_test_message ("case %u: %s", i, cases[i].escaped);
      g_assert_nonnull (record);
      g_assert_cmpstr (record->ts, ==, cases[i].shown);
      g_assert_cmpstr (record->client, ==, cases[i].shown);
      g_assert_cmpstr (record->tool, ==, cases[i].shown);
      g_assert_cmpstr (record->permission, ==, cases[i].shown);
      g_assert_cmpstr (record->result, ==, cases[i].shown);
      g_assert_cmpstr (record->undo_step, ==, cases[i].shown);
      /* args are shown as JSON text, which keeps escapes like \n; only
       * check that nothing unsafe survives.
       */
      g_assert_null (strstr (record->args, "\342\200\256"));
      g_assert_null (strstr (record->args, "\342\200\213"));

      gimp_agent_record_free (record);
      g_free (line);
    }
}

static void
test_display_text (void)
{
  gchar *text;

  /* Invalid UTF-8 is made valid, not passed on. */
  text = gimp_agent_display_text ("a\377b", -1);
  g_assert_true (g_utf8_validate (text, -1, NULL));
  g_free (text);

  /* The cut counts characters. */
  text = gimp_agent_display_text ("\303\251\303\251\303\251\303\251", 3);
  g_assert_cmpstr (text, ==, "\303\251\303\251\342\200\246");
  g_free (text);

  text = gimp_agent_display_text ("  \342\200\256  ", -1);
  g_assert_cmpstr (text, ==, "\357\277\275");
  g_free (text);

  g_assert_null (gimp_agent_display_text (NULL, -1));
}

/* The time column slices only an ASCII stamp; anything else is shown
 * sanitized and is never cut inside a character.
 */
static void
test_record_time_label (void)
{
  static const struct
  {
    const gchar *ts;
    const gchar *label;
  }
  cases[] =
  {
    { "2026-12-22T18:03:00+0100", "18:03:00"       },
    { "2026-12-21T18:03:00+0100", "12-21 18:03:00" },
    { "\303\251\303\251\303\251\303\251-12-22T18:03:00",
      "\303\251\303\251\303\251\303\251-12-22T18:03:00" },
    { "2026-12-22T18:03",         "2026-12-22T18:03" },
    { "2026-12-22\342\200\25618:03:00", "2026-12-22\357\277\27518:03:00" },
  };
  guint i;

  for (i = 0; i < G_N_ELEMENTS (cases); i++)
    {
      GimpAgentRecord *record;
      gchar           *line;
      gchar           *label;

      line   = g_strdup_printf ("{\"ts\": \"%s\", \"tool\": \"t\"}",
                                cases[i].ts);
      record = gimp_agent_record_parse (line, -1);
      label  = gimp_agent_record_time_label (record, "2026-12-22");

      g_test_message ("case %u", i);
      g_assert_true (g_utf8_validate (label, -1, NULL));
      g_assert_cmpstr (label, ==, cases[i].label);

      g_free (label);
      gimp_agent_record_free (record);
      g_free (line);
    }
}


/*  log reader  */

static void
test_reader_missing_then_incremental (Fixture       *f,
                                      gconstpointer  data)
{
  GimpAgentLogReader *reader = gimp_agent_log_reader_new (f->log);
  GPtrArray          *records;

  g_assert_cmpstr (gimp_agent_log_reader_get_path (reader), ==, f->log);

  /* No log yet: nothing, and no error. */
  records = poll_ok (reader, NULL);
  g_assert_cmpuint (records->len, ==, 0);
  g_ptr_array_unref (records);

  append (f->log, CALL_LINE);
  records = poll_ok (reader, NULL);
  g_assert_cmpuint (records->len, ==, 1);
  g_ptr_array_unref (records);

  /* A record written in two pieces is returned once, when complete. */
  append (f->log, "{\"tool\": \"half");
  records = poll_ok (reader, NULL);
  g_assert_cmpuint (records->len, ==, 0);
  g_ptr_array_unref (records);

  /* A blank line gives no row; a line that is not a record gives an
   * "unreadable entry" row, so a damaged log cannot hide calls.
   */
  append (f->log, "_done\", \"ok\": true}\n\nnot json\n");
  records = poll_ok (reader, NULL);
  g_assert_cmpuint (records->len, ==, 2);
  g_assert_cmpstr (record_tool (records, 0), ==, "half_done");
  g_assert_false (((GimpAgentRecord *) records->pdata[1])->ok);
  g_assert_cmpstr (record_tool (records, 1), ==, "unreadable entry");
  g_assert_cmpstr (((GimpAgentRecord *) records->pdata[1])->result, ==, "not json");
  g_ptr_array_unref (records);

  /* Nothing new. */
  records = poll_ok (reader, NULL);
  g_assert_cmpuint (records->len, ==, 0);
  g_ptr_array_unref (records);

  gimp_agent_log_reader_free (reader);
}

static void
test_reader_truncation (Fixture       *f,
                        gconstpointer  data)
{
  GimpAgentLogReader *reader;
  GPtrArray          *records;

  append (f->log, CALL_LINE CALL_LINE CALL_LINE);

  reader  = gimp_agent_log_reader_new (f->log);
  records = poll_ok (reader, NULL);
  g_assert_cmpuint (records->len, ==, 3);
  g_ptr_array_unref (records);

  /* Same file, emptied and rewritten shorter. */
  truncate_file (f->log, "{\"tool\": \"after_truncate\"}\n");
  records = poll_ok (reader, NULL);
  g_assert_cmpuint (records->len, ==, 1);
  g_assert_cmpstr (record_tool (records, 0), ==, "after_truncate");
  g_ptr_array_unref (records);

  gimp_agent_log_reader_free (reader);
}

static void
test_reader_rotation (Fixture       *f,
                      gconstpointer  data)
{
  GimpAgentLogReader *reader;
  GPtrArray          *records;
  gchar              *old = g_strconcat (f->log, ".1", NULL);

  append (f->log, "{\"tool\": \"one\"}\n");

  reader  = gimp_agent_log_reader_new (f->log);
  records = poll_ok (reader, NULL);
  g_assert_cmpuint (records->len, ==, 1);
  g_ptr_array_unref (records);

  /* Written after the last poll, then rotated away like ActivityLog does:
   * the reader must still pick it up from <log>.1, then read the new log.
   */
  append (f->log, "{\"tool\": \"two\"}\n");
  g_assert_cmpint (g_rename (f->log, old), ==, 0);
  append (f->log, "{\"tool\": \"three\"}\n{\"tool\": \"four\"}\n");

  records = poll_ok (reader, NULL);
  g_assert_cmpuint (records->len, ==, 3);
  g_assert_cmpstr (record_tool (records, 0), ==, "two");
  g_assert_cmpstr (record_tool (records, 1), ==, "three");
  g_assert_cmpstr (record_tool (records, 2), ==, "four");
  g_ptr_array_unref (records);

  /* Log removed altogether: no error, then a new one is read in full. */
  g_unlink (f->log);
  records = poll_ok (reader, NULL);
  g_ptr_array_unref (records);

  append (f->log, "{\"tool\": \"five\"}\n");
  records = poll_ok (reader, NULL);
  g_assert_cmpuint (records->len, ==, 1);
  g_assert_cmpstr (record_tool (records, 0), ==, "five");
  g_ptr_array_unref (records);

  gimp_agent_log_reader_free (reader);
  g_free (old);
}

static void
test_reader_initial_tail (Fixture       *f,
                          gconstpointer  data)
{
  GimpAgentLogReader *reader;
  GPtrArray          *records;
  GString            *text = g_string_new (NULL);
  gsize               line_len = strlen (CALL_LINE);
  guint               n = (GIMP_AGENT_LOG_INITIAL_TAIL / line_len) * 3;
  guint               i;
  gboolean            more = TRUE;

  /* Three tails' worth of records: only the last tail is parsed. */
  for (i = 0; i < n; i++)
    g_string_append (text, CALL_LINE);
  write_file (f->log, text->str);

  reader  = gimp_agent_log_reader_new (f->log);
  records = poll_ok (reader, &more);

  /* The tail may fill the read exactly; then one more (empty) poll. */
  if (more)
    {
      GPtrArray *rest = poll_ok (reader, &more);

      g_assert_cmpuint (rest->len, ==, 0);
      g_ptr_array_unref (rest);
    }

  g_assert_false (more);
  g_assert_cmpuint (records->len, >, 0);
  /* The first, partial line of the tail is dropped, not misparsed. */
  g_assert_cmpuint (records->len, <=,
                    GIMP_AGENT_LOG_INITIAL_TAIL / line_len);
  g_assert_cmpuint (records->len, >=,
                    GIMP_AGENT_LOG_INITIAL_TAIL / line_len - 1);
  for (i = 0; i < records->len; i++)
    g_assert_cmpstr (record_tool (records, i), ==, "image_list");

  g_ptr_array_unref (records);
  gimp_agent_log_reader_free (reader);
  g_string_free (text, TRUE);
}

static void
test_reader_capped_read (Fixture       *f,
                         gconstpointer  data)
{
  GimpAgentLogReader *reader;
  GPtrArray          *records;
  GString            *text = g_string_new (NULL);
  gsize               line_len = strlen (CALL_LINE);
  guint               n = (GIMP_AGENT_LOG_MAX_READ / line_len) * 2;
  guint               total = 0;
  guint               i;
  gboolean            more = FALSE;

  reader  = gimp_agent_log_reader_new (f->log);
  records = poll_ok (reader, NULL);  /* start on the (missing) log */
  g_ptr_array_unref (records);

  for (i = 0; i < n; i++)
    g_string_append (text, CALL_LINE);
  append (f->log, text->str);

  /* Appended after the start: all of it is read, in capped pieces. */
  for (i = 0; i < 10; i++)
    {
      records = poll_ok (reader, &more);
      total  += records->len;
      g_ptr_array_unref (records);

      if (! more)
        break;
    }

  g_assert_false (more);
  g_assert_cmpuint (i, >=, 1);
  g_assert_cmpuint (total, ==, n);

  gimp_agent_log_reader_free (reader);
  g_string_free (text, TRUE);
}

static void
test_reader_overlong_line (Fixture       *f,
                           gconstpointer  data)
{
  GimpAgentLogReader *reader;
  GPtrArray          *records;
  GString            *text = g_string_new ("{\"tool\": \"huge\", \"x\": \"");

  reader  = gimp_agent_log_reader_new (f->log);
  records = poll_ok (reader, NULL);
  g_ptr_array_unref (records);

  while (text->len < GIMP_AGENT_LOG_MAX_LINE + 1000)
    g_string_append (text, "0123456789abcdef");
  g_string_append (text, "\"}\n{\"tool\": \"next\"}\n");
  append (f->log, text->str);

  /* The long line is not parsed, but it leaves a row. */
  records = poll_ok (reader, NULL);
  g_assert_cmpuint (records->len, ==, 2);
  g_assert_cmpstr (record_tool (records, 0), ==, "entry too long");
  g_assert_false (((GimpAgentRecord *)
                   g_ptr_array_index (records, 0))->ok);
  g_assert_cmpstr (record_tool (records, 1), ==, "next");
  g_ptr_array_unref (records);

  gimp_agent_log_reader_free (reader);
  g_string_free (text, TRUE);
}


/*  settings  */

static void
test_settings_defaults (void)
{
  GimpAgentSettings *settings = gimp_agent_settings_new_default ();

  g_assert_true (settings->enabled);
  g_assert_cmpint (settings->permission, ==, GIMP_AGENT_PERMISSION_EDIT);
  g_assert_cmpint (settings->port, ==, GIMP_AGENT_DEFAULT_PORT);
  g_assert_false (settings->allow_remote);
  g_assert_cmpuint (g_strv_length (settings->export_dirs), ==, 0);
  g_assert_cmpuint (g_strv_length (settings->open_dirs), ==, 0);
  g_assert_cmpuint (g_strv_length (settings->allowed_hosts), ==, 0);

  gimp_agent_settings_free (settings);
}

static void
test_settings_parse_valid (void)
{
  GPtrArray         *warnings = g_ptr_array_new_with_free_func (g_free);
  GimpAgentSettings *settings;

  settings = gimp_agent_settings_parse (
    "{\"enabled\": false, \"permission\": \"full\", \"port\": 0, "
    "\"allow_remote\": true, \"export_dirs\": [\"/a\", \"/b\"], "
    "\"open_dirs\": [], \"allowed_hosts\": [\"gaimp.local\"], "
    "\"call_timeout\": 30, \"future_key\": {\"x\": 1}}", -1, warnings);

  g_assert_cmpuint (warnings->len, ==, 0);
  g_assert_false (settings->enabled);
  g_assert_cmpint (settings->permission, ==, GIMP_AGENT_PERMISSION_FULL);
  g_assert_cmpint (settings->port, ==, 0);
  g_assert_true (settings->allow_remote);
  g_assert_cmpuint (g_strv_length (settings->export_dirs), ==, 2);
  g_assert_cmpstr (settings->export_dirs[1], ==, "/b");
  g_assert_cmpstr (settings->allowed_hosts[0], ==, "gaimp.local");

  gimp_agent_settings_free (settings);
  g_ptr_array_unref (warnings);
}

static void
test_settings_parse_invalid (void)
{
  /* Same rules as Settings._load() in gaimp_mcp_server.py: each invalid
   * key gives one warning, and any invalid key keeps the bridge off (one
   * more warning says so).  The other values stay at their defaults.
   */
  static const struct
  {
    const gchar *json;
    guint        n_warnings;
  }
  cases[] =
  {
    { "{\"enabled\": 1}",                    2 },  /* int is not bool    */
    { "{\"port\": true}",                    2 },  /* bool is not int    */
    { "{\"port\": 65536}",                   2 },
    { "{\"port\": -1}",                      2 },
    { "{\"port\": 39217.0}",                 2 },  /* float is not int   */
    { "{\"port\": \"39217\"}",               2 },
    { "{\"permission\": \"admin\"}",         2 },
    { "{\"permission\": \"FULL\"}",          2 },
    { "{\"export_dirs\": \"/tmp\"}",         2 },
    { "{\"open_dirs\": [\"/a\", 2]}",        2 },
    { "{\"allowed_hosts\": null}",           2 },
    { "{\"call_timeout\": 0}",               2 },
    { "{\"call_timeout\": 3601}",            2 },
    { "{\"bind\": 127}",                     2 },
    { "{\"unknown\": [1, 2]}",               0 },  /* ignored silently   */
    { "{\"enabled\": 1, \"port\": \"x\"}",   3 },
  };
  guint i;

  for (i = 0; i < G_N_ELEMENTS (cases); i++)
    {
      GPtrArray         *warnings = g_ptr_array_new_with_free_func (g_free);
      GimpAgentSettings *settings;

      settings = gimp_agent_settings_parse (cases[i].json, -1, warnings);

      g_test_message ("case %u: %s", i, cases[i].json);
      g_assert_cmpuint (warnings->len, ==, cases[i].n_warnings);
      g_assert_true (settings->invalid == (cases[i].n_warnings > 0));
      g_assert_true (settings->enabled == ! settings->invalid);
      g_assert_cmpint (settings->permission, ==, GIMP_AGENT_PERMISSION_EDIT);
      g_assert_cmpint (settings->port, ==, GIMP_AGENT_DEFAULT_PORT);
      g_assert_cmpuint (g_strv_length (settings->export_dirs), ==, 0);
      g_assert_cmpuint (g_strv_length (settings->open_dirs), ==, 0);
      g_assert_cmpuint (g_strv_length (settings->allowed_hosts), ==, 0);

      gimp_agent_settings_free (settings);
      g_ptr_array_unref (warnings);
    }
}

static void
test_settings_parse_unreadable (void)
{
  /* A file that is there but unusable never falls back to "on". */
  const gchar *bad[] = {
    "", "{", "[]", "\"x\"", "{\"port\": 1,}",
    "{\"enabled\": false}{\"b\": 2}",
    "\357\273\277{\"enabled\": true}",
    "{\"enabled\": true} // on",
    "{\"enabled\": true, \"x\": NaN}",
  };
  guint i;

  for (i = 0; i < G_N_ELEMENTS (bad); i++)
    {
      GPtrArray         *warnings = g_ptr_array_new_with_free_func (g_free);
      GimpAgentSettings *settings;

      settings = gimp_agent_settings_parse (bad[i], -1, warnings);

      g_test_message ("case %u: %s", i, bad[i]);
      g_assert_cmpuint (warnings->len, ==, 2);
      g_assert_true (settings->invalid);
      g_assert_false (settings->enabled);
      g_assert_cmpint (settings->permission, ==, GIMP_AGENT_PERMISSION_EDIT);

      gimp_agent_settings_free (settings);
      g_ptr_array_unref (warnings);
    }
}

/* Two JSON values in one file used to hit a json-glib assertion (abort)
 * in json_parser_get_root(); all three readers must refuse it instead.
 */
static void
test_two_values (Fixture       *f,
                 gconstpointer  data)
{
  const gchar         *two = "{\"a\":1}{\"b\":2}";
  GimpAgentSettings   *settings;
  GimpAgentRecord     *record;
  GimpAgentServerInfo *info;
  GimpAgentLogReader  *reader;
  GPtrArray           *records;
  GError              *error = NULL;

  g_assert_false (gimp_agent_json_check (two, -1, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
  g_clear_error (&error);

  settings = gimp_agent_settings_parse (two, -1, NULL);
  g_assert_true (settings->invalid);
  g_assert_false (settings->enabled);
  gimp_agent_settings_free (settings);

  record = gimp_agent_record_parse ("{\"tool\": \"a\"}{\"tool\": \"b\"}", -1);
  g_assert_cmpstr (record->tool, ==, "unreadable entry");
  gimp_agent_record_free (record);

  info = gimp_agent_server_info_parse (two, -1);
  g_assert_null (info);
  info = gimp_agent_server_info_parse ("{\"url\": \"x\"} {}", -1);
  g_assert_null (info);

  /* And through the files. */
  write_file (f->log, "{\"tool\": \"a\"}{\"tool\": \"b\"}\n");
  reader  = gimp_agent_log_reader_new (f->log);
  records = poll_ok (reader, NULL);
  g_assert_cmpuint (records->len, ==, 1);
  g_assert_cmpstr (record_tool (records, 0), ==, "unreadable entry");
  g_ptr_array_unref (records);
  gimp_agent_log_reader_free (reader);

  {
    gchar *path = g_build_filename (f->dir, GIMP_AGENT_SETTINGS_FILENAME, NULL);

    write_file (path, two);
    settings = gimp_agent_settings_load (f->dir, NULL);
    g_assert_false (settings->enabled);
    gimp_agent_settings_free (settings);
    g_free (path);

    path = g_build_filename (f->dir, GIMP_AGENT_SERVER_FILENAME, NULL);
    write_file (path, two);
    g_assert_null (gimp_agent_server_info_load (f->dir));
    g_free (path);
  }
}

/* plug-ins/gaimp-mcp/tests/strict-json-corpus.json: the Python bridge
 * runs the same cases, so both sides accept and refuse the same files.
 */
static void
test_settings_corpus (void)
{
  const gchar *path = g_getenv ("GAIMP_STRICT_JSON_CORPUS");
  JsonParser  *parser;
  JsonArray   *cases;
  GError      *error = NULL;
  guint        i;
  guint        n_valid = 0;

  if (! path)
    {
      g_test_message ("GAIMP_STRICT_JSON_CORPUS is not set");
      g_test_fail ();
      return;
    }

  parser = json_parser_new ();
  json_parser_load_from_file (parser, path, &error);
  g_assert_no_error (error);

  cases = json_object_get_array_member (
            json_node_get_object (json_parser_get_root (parser)), "cases");
  g_assert_cmpuint (json_array_get_length (cases), >, 40);

  for (i = 0; i < json_array_get_length (cases); i++)
    {
      JsonObject        *c     = json_array_get_object_element (cases, i);
      const gchar       *name  = json_object_get_string_member (c, "name");
      gboolean           valid = json_object_get_boolean_member (c, "valid");
      GimpAgentSettings *settings;
      guchar            *bytes;
      gsize              len;

      if (json_object_has_member (c, "b64"))
        {
          bytes = g_base64_decode (json_object_get_string_member (c, "b64"),
                                   &len);
        }
      else
        {
          bytes = (guchar *) g_strdup (json_object_get_string_member (c,
                                                                      "text"));
          len   = strlen ((gchar *) bytes);
        }

      g_test_message ("corpus case: %s", name);
      settings = gimp_agent_settings_parse ((gchar *) bytes, len, NULL);

      if (valid)
        {
          n_valid++;
          g_assert_false (settings->invalid);
          g_assert_true (settings->enabled);
          g_assert_cmpint (settings->permission, ==,
                           GIMP_AGENT_PERMISSION_READ_ONLY);
        }
      else
        {
          g_assert_true (settings->invalid);
          g_assert_false (settings->enabled);
        }

      gimp_agent_settings_free (settings);
      g_free (bytes);
    }

  g_assert_cmpuint (n_valid, >, 0);
  g_object_unref (parser);
}

/* Saving must never write what the bridge would refuse. */
static void
test_settings_to_data_strict (void)
{
  GimpAgentSettings *settings;
  GimpAgentSettings *reread;
  GError            *error = NULL;
  gchar             *data;

  /* Invalid known keys are dropped, valid unknown ones kept. */
  settings = gimp_agent_settings_parse (
    "{\"call_timeout\": 0, \"bind\": 5, \"future\": [1], "
    "\"enabled\": true}", -1, NULL);
  g_assert_true (settings->invalid);
  settings->enabled = TRUE;

  data = gimp_agent_settings_to_data (settings, &error);
  g_assert_no_error (error);
  g_assert_true (gimp_agent_json_check (data, -1, NULL));
  g_assert_null (strstr (data, "call_timeout"));
  g_assert_null (strstr (data, "\"bind\""));
  g_assert_nonnull (strstr (data, "future"));

  reread = gimp_agent_settings_parse (data, -1, NULL);
  g_assert_false (reread->invalid);
  g_assert_true (reread->enabled);
  gimp_agent_settings_free (reread);
  g_free (data);

  /* A folder name that is not UTF-8 (filesystem encoding) is refused. */
  g_strfreev (settings->export_dirs);
  settings->export_dirs = g_new0 (gchar *, 2);
  settings->export_dirs[0] = g_strdup ("/home/\351l\350ve");

  data = gimp_agent_settings_to_data (settings, &error);
  g_assert_null (data);
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
  g_clear_error (&error);

  g_strfreev (settings->export_dirs);
  settings->export_dirs = g_new0 (gchar *, 1);
  g_strfreev (settings->allowed_hosts);
  settings->allowed_hosts = g_new0 (gchar *, 2);
  settings->allowed_hosts[0] = g_strdup ("h\377st");

  data = gimp_agent_settings_to_data (settings, &error);
  g_assert_null (data);
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
  g_clear_error (&error);

  gimp_agent_settings_free (settings);
}

/* A file that is there but cannot be read keeps the bridge off. */
static void
test_settings_load_fail_closed (Fixture       *f,
                                gconstpointer  data)
{
  GPtrArray         *warnings = g_ptr_array_new_with_free_func (g_free);
  GimpAgentSettings *settings;
  gchar             *path;
  GError            *error = NULL;

  path = g_build_filename (f->dir, GIMP_AGENT_SETTINGS_FILENAME, NULL);

  /* A directory in its place: reading fails with something else than
   * "no such file".
   */
  g_assert_cmpint (g_mkdir (path, 0700), ==, 0);
  settings = gimp_agent_settings_load (f->dir, warnings);
  g_assert_cmpuint (warnings->len, ==, 2);
  g_assert_true (settings->invalid);
  g_assert_false (settings->enabled);
  gimp_agent_settings_free (settings);
  g_rmdir (path);

  /* Saving from the fail-closed state writes a valid, disabled file. */
  write_file (path, "{\"enabled\": true, \"permission\": \"read-only\", "
                    "\"port\": 70000}");
  settings = gimp_agent_settings_load (f->dir, NULL);
  g_assert_true (settings->invalid);
  g_assert_false (settings->enabled);
  g_assert_cmpint (settings->permission, ==, GIMP_AGENT_PERMISSION_READ_ONLY);
  g_assert_true (gimp_agent_settings_save (settings, f->dir, &error));
  g_assert_no_error (error);
  gimp_agent_settings_free (settings);

  settings = gimp_agent_settings_load (f->dir, NULL);
  g_assert_false (settings->invalid);
  g_assert_false (settings->enabled);
  g_assert_cmpint (settings->permission, ==, GIMP_AGENT_PERMISSION_READ_ONLY);
  g_assert_cmpint (settings->port, ==, GIMP_AGENT_DEFAULT_PORT);
  gimp_agent_settings_free (settings);

  g_free (path);
  g_ptr_array_unref (warnings);
}

/* The strict checker on its own: what json-glib alone would accept. */
static void
test_json_check (void)
{
  static const struct
  {
    const gchar *json;
    gboolean     ok;
  }
  cases[] =
  {
    { "{}",                            TRUE  },
    { " {\"a\": [1, 2.5e3, -0, null, true, false, \"\\u00e9\"]} ", TRUE },
    { "{\"a\": \"\\ud83d\\ude00\"}",       TRUE  },
    { "{\"a\": 1, \"b\": {\"a\": 2}}",       TRUE  },  /* same key, other object */
    { "{\"a\": 1, \"a\": 2}",                FALSE },
    { "{'a': 1}",                      FALSE },
    { "{\"a\": 1} /* c */",            FALSE },
    { "{\"a\": \"\t\"}",                 FALSE },
    { "{\"a\": \"\\ud800\"}",           FALSE },
    { "{\"a\": \"\\u0000\"}",           FALSE },
    { "{\"a\": 1e999}",                FALSE },
    { "{\"a\": -1e999}",               FALSE },
    { "{\"a\": Infinity}",             FALSE },
    { "{\"a\": 00}",                   FALSE },
    { "{\"a\": 1e}",                   FALSE },
    { "{\"a\": -}",                    FALSE },
    { "{\"a\": tru}",                  FALSE },
    { "{\"a\" 1}",                     FALSE },
    { "{\"a\": [1 2]}",                FALSE },
    { "{\"a\": 1",                     FALSE },
    { "{\"a\": \"x",                    FALSE },
    { "{\"a\": \"x\\",                  FALSE },
    { "{\"a\": \"\\u12\"}",             FALSE },
  };
  guint i;

  for (i = 0; i < G_N_ELEMENTS (cases); i++)
    {
      GError *error = NULL;

      g_test_message ("case %u: %s", i, cases[i].json);
      g_assert_true (gimp_agent_json_check (cases[i].json, -1, &error) ==
                     cases[i].ok);
      if (cases[i].ok)
        g_assert_no_error (error);
      else
        g_assert_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
      g_clear_error (&error);
    }

  /* Embedded NUL with an explicit length. */
  g_assert_false (gimp_agent_json_check ("{\"a\": 1}\0", 9, NULL));
}

static void
test_settings_load_missing (Fixture       *f,
                            gconstpointer  data)
{
  GPtrArray         *warnings = g_ptr_array_new_with_free_func (g_free);
  GimpAgentSettings *settings;
  GimpAgentSettings *defaults = gimp_agent_settings_new_default ();

  /* No settings.json is normal (first run): defaults, no warning. */
  settings = gimp_agent_settings_load (f->dir, warnings);
  g_assert_cmpuint (warnings->len, ==, 0);
  g_assert_true (gimp_agent_settings_equal (settings, defaults));

  gimp_agent_settings_free (settings);
  gimp_agent_settings_free (defaults);
  g_ptr_array_unref (warnings);
}

static void
test_settings_save_roundtrip (Fixture       *f,
                              gconstpointer  data)
{
  GimpAgentSettings *settings;
  GimpAgentSettings *loaded;
  GPtrArray         *warnings = g_ptr_array_new_with_free_func (g_free);
  gchar             *bridge   = g_build_filename (f->dir, "sub", "gaimp-mcp",
                                                  NULL);
  gchar             *path     = g_build_filename (bridge,
                                                  GIMP_AGENT_SETTINGS_FILENAME,
                                                  NULL);
  gchar             *text;
  JsonParser        *parser;
  JsonObject        *object;
  GError            *error = NULL;
  GStatBuf           st;

  settings = gimp_agent_settings_parse (
    "{\"bind\": \"127.0.0.1\", \"call_timeout\": 45, "
    "\"allowed_origins\": [\"http://localhost:3000\"], "
    "\"future_key\": {\"x\": [1, 2]}, \"port\": 1234}", -1, NULL);

  settings->enabled    = FALSE;
  settings->permission = GIMP_AGENT_PERMISSION_READ_ONLY;
  settings->port       = 40000;
  g_strfreev (settings->export_dirs);
  settings->export_dirs = g_strsplit ("/srv/out:/home/u/Pictures", ":", -1);

  g_assert_true (gimp_agent_settings_save (settings, bridge, &error));
  g_assert_no_error (error);

#ifndef G_OS_WIN32
  g_assert_cmpint (g_stat (path, &st), ==, 0);
  g_assert_cmpint (st.st_mode & 0777, ==, 0600);
  g_assert_cmpint (g_stat (bridge, &st), ==, 0);
  g_assert_cmpint (st.st_mode & 0777, ==, 0700);
#endif

  /* No temporary file left behind. */
  {
    GDir *dir = g_dir_open (bridge, 0, NULL);

    g_assert_cmpstr (g_dir_read_name (dir), ==, GIMP_AGENT_SETTINGS_FILENAME);
    g_assert_null (g_dir_read_name (dir));
    g_dir_close (dir);
  }

  loaded = gimp_agent_settings_load (bridge, warnings);
  g_assert_cmpuint (warnings->len, ==, 0);
  g_assert_true (gimp_agent_settings_equal (settings, loaded));
  g_assert_false (loaded->enabled);
  g_assert_cmpint (loaded->port, ==, 40000);
  g_assert_cmpstr (loaded->export_dirs[1], ==, "/home/u/Pictures");

  /* Keys the page does not edit are kept as they were. */
  g_file_get_contents (path, &text, NULL, &error);
  g_assert_no_error (error);

  parser = json_parser_new ();
  g_assert_true (json_parser_load_from_data (parser, text, -1, &error));
  object = json_node_get_object (json_parser_get_root (parser));

  g_assert_cmpstr (json_object_get_string_member (object, "bind"), ==,
                   "127.0.0.1");
  g_assert_cmpint (json_object_get_int_member (object, "call_timeout"), ==, 45);
  g_assert_cmpstr (json_object_get_string_member (object, "permission"), ==,
                   "read-only");
  g_assert_cmpuint (json_array_get_length (
                      json_object_get_array_member (object, "allowed_origins")),
                    ==, 1);
  g_assert_true (json_object_has_member (
                   json_object_get_object_member (object, "future_key"), "x"));
  g_assert_true (g_str_has_suffix (text, "}\n"));

  /* Saving does not change the settings' own copy of the object. */
  g_assert_cmpint (json_object_get_int_member (settings->object, "port"), ==,
                   1234);

  g_object_unref (parser);
  g_free (text);
  gimp_agent_settings_free (loaded);
  gimp_agent_settings_free (settings);
  g_ptr_array_unref (warnings);
  g_free (path);
  g_free (bridge);
}

static void
test_settings_needs_save (void)
{
  GimpAgentSettings *valid   = gimp_agent_settings_new_default ();
  GimpAgentSettings *edited  = gimp_agent_settings_new_default ();
  GimpAgentSettings *invalid = gimp_agent_settings_parse ("{\"enabled\": 1",
                                                          -1, NULL);

  g_assert_true (invalid->invalid);

  /* Valid file: written only if the page changed something. */
  g_assert_false (gimp_agent_settings_needs_save (valid, edited, FALSE, FALSE));
  g_assert_false (gimp_agent_settings_needs_save (valid, edited, TRUE, FALSE));
  g_assert_false (gimp_agent_settings_needs_save (valid, edited, TRUE, TRUE));

  edited->port = 40001;
  g_assert_false (gimp_agent_settings_needs_save (valid, edited, TRUE, FALSE));
  g_assert_true (gimp_agent_settings_needs_save (valid, edited, TRUE, TRUE));
  g_assert_true (gimp_agent_settings_needs_save (valid, edited, FALSE, TRUE));

  /* Invalid file: never on a plain OK, nor after a reset of a page that
   * was never shown; only after the page was shown and edited.
   */
  g_assert_false (gimp_agent_settings_needs_save (invalid, edited, FALSE, FALSE));
  g_assert_false (gimp_agent_settings_needs_save (invalid, edited, TRUE, FALSE));
  g_assert_false (gimp_agent_settings_needs_save (invalid, edited, FALSE, TRUE));
  g_assert_true (gimp_agent_settings_needs_save (invalid, edited, TRUE, TRUE));

  gimp_agent_settings_free (invalid);
  gimp_agent_settings_free (edited);
  gimp_agent_settings_free (valid);
}

static void
test_settings_backup (Fixture       *f,
                      gconstpointer  data)
{
  const gchar  hand[]  = "{ \"enabled\": true, // my note\n \"port\": 4 }\n";
  gchar       *path    = g_build_filename (f->dir, GIMP_AGENT_SETTINGS_FILENAME,
                                           NULL);
  gchar       *backup  = g_strconcat (path, GIMP_AGENT_SETTINGS_BACKUP_SUFFIX,
                                      NULL);
  gchar       *text    = NULL;
  gsize        len     = 0;
  GError      *error   = NULL;
  GStatBuf     st;

  /* No settings.json: nothing to keep, and no .bak made. */
  g_assert_true (gimp_agent_settings_backup (f->dir, &error));
  g_assert_no_error (error);
  g_assert_false (g_file_test (backup, G_FILE_TEST_EXISTS));

  /* The exact bytes of a hand-edited (invalid) file, private. */
  g_assert_true (g_file_set_contents (path, hand, sizeof (hand) - 1, &error));
  g_assert_true (gimp_agent_settings_backup (f->dir, &error));
  g_assert_no_error (error);
  g_assert_true (g_file_get_contents (backup, &text, &len, &error));
  g_assert_cmpmem (text, len, hand, sizeof (hand) - 1);
  g_clear_pointer (&text, g_free);

#ifndef G_OS_WIN32
  g_assert_cmpint (g_stat (backup, &st), ==, 0);
  g_assert_cmpint (st.st_mode & 0777, ==, 0600);

  /* A symlink planted as the .bak is replaced, not written through. */
  {
    gchar *victim = g_build_filename (f->dir, "victim", NULL);

    g_assert_true (g_file_set_contents (victim, "keep", -1, &error));
    g_unlink (backup);
    g_assert_cmpint (symlink (victim, backup), ==, 0);

    g_assert_true (gimp_agent_settings_backup (f->dir, &error));
    g_assert_no_error (error);

    g_assert_true (g_file_get_contents (victim, &text, NULL, &error));
    g_assert_cmpstr (text, ==, "keep");
    g_clear_pointer (&text, g_free);

    g_assert_cmpint (g_lstat (backup, &st), ==, 0);
    g_assert_true (S_ISREG (st.st_mode));
    g_assert_cmpint (st.st_mode & 0777, ==, 0600);

    /* A symlinked settings.json is not followed: the link's target is
     * never read, and the old .bak is left as it was.
     */
    g_unlink (path);
    g_assert_cmpint (symlink (victim, path), ==, 0);
    g_assert_true (gimp_agent_settings_backup (f->dir, &error));
    g_assert_no_error (error);
    g_assert_true (g_file_get_contents (backup, &text, &len, &error));
    g_assert_cmpmem (text, len, hand, sizeof (hand) - 1);
    g_clear_pointer (&text, g_free);

    /* Something that is not a regular file cannot be kept: refuse, so
     * the caller does not replace it either.
     */
    g_unlink (path);
    g_assert_cmpint (g_mkdir (path, 0700), ==, 0);
    g_assert_false (gimp_agent_settings_backup (f->dir, &error));
    g_assert_nonnull (error);
    /* The message names the file and says what to do. */
    g_assert_nonnull (strstr (error->message, path));
    g_assert_nonnull (strstr (error->message, "Move it"));
    g_clear_error (&error);
    g_rmdir (path);

    /* A FIFO is refused the same way, without blocking on it. */
    g_assert_cmpint (mkfifo (path, 0600), ==, 0);
    g_assert_false (gimp_agent_settings_backup (f->dir, &error));
    g_assert_nonnull (error);
    g_assert_nonnull (strstr (error->message, "not a regular file"));
    g_clear_error (&error);
    g_unlink (path);

    /* So is a file too large to be settings. */
    {
      gsize  big_len = 4 * 1024 * 1024 + 1;
      gchar *big     = g_malloc0 (big_len);

      g_assert_true (g_file_set_contents (path, big, big_len, &error));
      g_free (big);
    }
    g_assert_false (gimp_agent_settings_backup (f->dir, &error));
    g_assert_nonnull (error);
    g_assert_nonnull (strstr (error->message, path));
    g_assert_nonnull (strstr (error->message, "larger than 4 MiB"));
    g_clear_error (&error);
    g_unlink (path);

    /* A second backup keeps the first one as .bak.1. */
    {
      gchar *older = g_strconcat (backup, ".1", NULL);

      g_unlink (backup);
      g_assert_true (g_file_set_contents (path, "first", -1, &error));
      g_assert_true (gimp_agent_settings_backup (f->dir, &error));
      g_assert_true (g_file_set_contents (path, "second", -1, &error));
      g_assert_true (gimp_agent_settings_backup (f->dir, &error));
      g_assert_no_error (error);

      g_assert_true (g_file_get_contents (backup, &text, NULL, &error));
      g_assert_cmpstr (text, ==, "second");
      g_clear_pointer (&text, g_free);
      g_assert_true (g_file_get_contents (older, &text, NULL, &error));
      g_assert_cmpstr (text, ==, "first");
      g_clear_pointer (&text, g_free);

      /* A world-readable .bak left by an older build is made 0600. */
      {
        GStatBuf st;

        g_assert_cmpint (g_chmod (backup, 0644), ==, 0);
        g_assert_true (g_file_set_contents (path, "third", -1, &error));
        g_assert_true (gimp_agent_settings_backup (f->dir, &error));
        g_assert_no_error (error);
        g_assert_cmpint (g_stat (older, &st), ==, 0);
        g_assert_cmpint (st.st_mode & 0777, ==, 0600);
      }

      g_unlink (older);
      g_unlink (backup);
      g_unlink (path);
      g_free (older);
    }

    g_free (victim);
  }
#endif

  g_free (backup);
  g_free (path);
}

static void
test_settings_equal (void)
{
  GimpAgentSettings *a = gimp_agent_settings_new_default ();
  GimpAgentSettings *b = gimp_agent_settings_new_default ();

  g_assert_true (gimp_agent_settings_equal (a, b));

  g_strfreev (b->allowed_hosts);
  b->allowed_hosts = g_strsplit ("h", ",", -1);
  g_assert_false (gimp_agent_settings_equal (a, b));

  g_strfreev (b->allowed_hosts);
  b->allowed_hosts = g_new0 (gchar *, 1);
  b->allow_remote  = TRUE;
  g_assert_false (gimp_agent_settings_equal (a, b));

  gimp_agent_settings_free (a);
  gimp_agent_settings_free (b);
}

static void
test_permission_strings (void)
{
  GimpAgentPermission p = GIMP_AGENT_PERMISSION_EDIT;

  g_assert_cmpstr (gimp_agent_permission_to_string (GIMP_AGENT_PERMISSION_READ_ONLY),
                   ==, "read-only");
  g_assert_cmpstr (gimp_agent_permission_to_string (GIMP_AGENT_PERMISSION_FULL),
                   ==, "full");

  g_assert_true (gimp_agent_permission_from_string ("full", &p));
  g_assert_cmpint (p, ==, GIMP_AGENT_PERMISSION_FULL);
  g_assert_false (gimp_agent_permission_from_string ("readonly", &p));
  g_assert_false (gimp_agent_permission_from_string (NULL, &p));
  g_assert_cmpint (p, ==, GIMP_AGENT_PERMISSION_FULL);
}

static void
test_folder_problem (Fixture       *f,
                     gconstpointer  data)
{
  gchar *gimp_dir = g_build_filename (f->dir, "config", NULL);
  gchar *inside   = g_build_filename (gimp_dir, "gaimp-mcp", NULL);
  gchar *prefix   = g_strconcat (gimp_dir, "-other", NULL);
  gchar *link     = g_build_filename (f->dir, "link", NULL);
  gchar *via_link = g_build_filename (link, "gaimp-mcp", NULL);

  g_mkdir_with_parents (inside, 0700);
  g_mkdir_with_parents (prefix, 0700);

  g_assert_nonnull (gimp_agent_folder_problem ("", gimp_dir));
  g_assert_nonnull (gimp_agent_folder_problem ("relative/dir", gimp_dir));
  g_assert_nonnull (gimp_agent_folder_problem ("file:///tmp", gimp_dir));
  g_assert_nonnull (gimp_agent_folder_problem (gimp_dir, gimp_dir));
  g_assert_nonnull (gimp_agent_folder_problem (inside, gimp_dir));

  /* A sibling whose name merely starts with the same characters. */
  g_assert_null (gimp_agent_folder_problem (prefix, gimp_dir));
  g_assert_null (gimp_agent_folder_problem (f->dir, gimp_dir));
  g_assert_null (gimp_agent_folder_problem (f->dir, NULL));

#ifndef G_OS_WIN32
  /* Through a symlink, like the bridge's realpath(). */
  g_assert_cmpint (symlink (gimp_dir, link), ==, 0);
  g_assert_nonnull (gimp_agent_folder_problem (via_link, gimp_dir));
#endif

  g_free (via_link);
  g_free (link);
  g_free (prefix);
  g_free (inside);
  g_free (gimp_dir);
}


/*  server.json and token  */

static void
test_server_info (Fixture       *f,
                  gconstpointer  data)
{
  GimpAgentServerInfo *info;
  gchar               *path = g_build_filename (f->dir,
                                                GIMP_AGENT_SERVER_FILENAME,
                                                NULL);
  gchar               *text;

  g_assert_null (gimp_agent_server_info_parse ("nope", -1));
  g_assert_null (gimp_agent_server_info_load (f->dir));

  text = g_strdup_printf ("{\"url\": \"http://127.0.0.1:39218/mcp\", "
                          "\"host\": \"127.0.0.1\", \"port\": 39218, "
                          "\"pid\": %d, \"permission\": \"edit\", "
                          "\"remote\": false, \"token_file\": \"/x/token\"}",
                          (gint) getpid ());
  write_file (path, text);

  info = gimp_agent_server_info_load (f->dir);
  g_assert_nonnull (info);
  g_assert_cmpstr (info->url, ==, "http://127.0.0.1:39218/mcp");
  g_assert_cmpint (info->port, ==, 39218);
  g_assert_cmpstr (info->permission, ==, "edit");
  g_assert_cmpstr (info->token_file, ==, "/x/token");
  g_assert_false (info->remote);
  g_assert_true (info->running);
  gimp_agent_server_info_free (info);
  g_free (text);

  /* Left behind by a bridge that is gone. */
  write_file (path, "{\"pid\": 2147483000, \"port\": \"bad\", "
                    "\"remote\": 1}");
  info = gimp_agent_server_info_load (f->dir);
  g_assert_nonnull (info);
  g_assert_false (info->running);
  g_assert_cmpint (info->port, ==, 0);
  g_assert_false (info->remote);
  g_assert_null (info->url);
  gimp_agent_server_info_free (info);

  g_free (path);
}

static void
test_token_regenerate (Fixture       *f,
                       gconstpointer  data)
{
  gchar    *bridge = g_build_filename (f->dir, "new", NULL);
  gchar    *marker = g_build_filename (bridge, GIMP_AGENT_TOKEN_REGENERATE,
                                       NULL);
  GError   *error  = NULL;
  GStatBuf  st;

  g_assert_false (gimp_agent_token_regenerate_pending (bridge));

  g_assert_true (gimp_agent_request_token_regenerate (bridge, &error));
  g_assert_no_error (error);
  g_assert_true (gimp_agent_token_regenerate_pending (bridge));

#ifndef G_OS_WIN32
  g_assert_cmpint (g_stat (marker, &st), ==, 0);
  g_assert_cmpint (st.st_mode & 0777, ==, 0600);
#endif

  /* Asking twice is fine. */
  g_assert_true (gimp_agent_request_token_regenerate (bridge, &error));
  g_assert_no_error (error);

  /* The bridge consumes the marker at startup. */
  g_unlink (marker);
  g_assert_false (gimp_agent_token_regenerate_pending (bridge));

  g_free (marker);
  g_free (bridge);
}


int
main (int    argc,
      char **argv)
{
  g_test_init (&argc, &argv, NULL);

  g_test_add_func ("/gaimp/agent-bridge/record/call", test_record_call);
  g_test_add_func ("/gaimp/agent-bridge/record/error-undo",
                   test_record_error_and_undo);
  g_test_add_func ("/gaimp/agent-bridge/record/event", test_record_event);
  g_test_add_func ("/gaimp/agent-bridge/record/garbage", test_record_garbage);
  g_test_add_func ("/gaimp/agent-bridge/record/shorten", test_record_shorten);
  g_test_add_func ("/gaimp/agent-bridge/record/display-controls",
                   test_record_display_controls);
  g_test_add_func ("/gaimp/agent-bridge/record/time-label",
                   test_record_time_label);
  g_test_add_func ("/gaimp/agent-bridge/display-text", test_display_text);
  g_test_add_func ("/gaimp/agent-bridge/json-check", test_json_check);

#define ADD(path, func) \
  g_test_add ("/gaimp/agent-bridge/" path, Fixture, NULL, \
              fixture_setup, func, fixture_teardown)

  ADD ("reader/incremental", test_reader_missing_then_incremental);
  ADD ("reader/truncation", test_reader_truncation);
  ADD ("reader/rotation", test_reader_rotation);
  ADD ("reader/initial-tail", test_reader_initial_tail);
  ADD ("reader/capped-read", test_reader_capped_read);
  ADD ("reader/overlong-line", test_reader_overlong_line);

  g_test_add_func ("/gaimp/agent-bridge/settings/defaults",
                   test_settings_defaults);
  g_test_add_func ("/gaimp/agent-bridge/settings/parse-valid",
                   test_settings_parse_valid);
  g_test_add_func ("/gaimp/agent-bridge/settings/parse-invalid",
                   test_settings_parse_invalid);
  g_test_add_func ("/gaimp/agent-bridge/settings/parse-unreadable",
                   test_settings_parse_unreadable);
  g_test_add_func ("/gaimp/agent-bridge/settings/corpus",
                   test_settings_corpus);
  g_test_add_func ("/gaimp/agent-bridge/settings/to-data-strict",
                   test_settings_to_data_strict);
  ADD ("settings/load-missing", test_settings_load_missing);
  ADD ("settings/load-fail-closed", test_settings_load_fail_closed);
  ADD ("two-values", test_two_values);
  ADD ("settings/save-roundtrip", test_settings_save_roundtrip);
  ADD ("settings/backup", test_settings_backup);
  g_test_add_func ("/gaimp/agent-bridge/settings/needs-save",
                   test_settings_needs_save);
  g_test_add_func ("/gaimp/agent-bridge/settings/equal", test_settings_equal);
  g_test_add_func ("/gaimp/agent-bridge/settings/permission-strings",
                   test_permission_strings);
  ADD ("settings/folder-problem", test_folder_problem);

  ADD ("server-info", test_server_info);
  ADD ("token-regenerate", test_token_regenerate);

#undef ADD

  return g_test_run ();
}
