/* GAIMP - AI-native image editor
 * Copyright (C) 2026 The GAIMP authors
 *
 * gimpagentbridge.h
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

#pragma once

/* Only GLib, GIO and json-glib: no GTK, no core, so the parsing and
 * validation can be unit tested on their own (app/tests/test-agent-bridge.c).
 *
 * The file formats are owned by plug-ins/gaimp-mcp/gaimp_mcp_server.py;
 * keep the two in sync.
 */

#define GIMP_AGENT_BRIDGE_DIRNAME      "gaimp-mcp"
#define GIMP_AGENT_ACTIVITY_FILENAME   "activity.jsonl"
#define GIMP_AGENT_SETTINGS_FILENAME   "settings.json"
#define GIMP_AGENT_SETTINGS_BACKUP_SUFFIX ".bak"
#define GIMP_AGENT_SERVER_FILENAME     "server.json"
#define GIMP_AGENT_TOKEN_FILENAME      "token"
#define GIMP_AGENT_TOKEN_REGENERATE    "token.regenerate"

#define GIMP_AGENT_DEFAULT_PORT        39217

/* How much of an existing log is read when the view starts: enough for
 * well over GIMP_AGENT_ACTIVITY_MAX_ROWS records, bounded so a full 8 MiB
 * log never has to be parsed.
 */
#define GIMP_AGENT_LOG_INITIAL_TAIL    (1024 * 1024)
/* Most bytes one poll reads; the rest is picked up by the next poll. */
#define GIMP_AGENT_LOG_MAX_READ        (1024 * 1024)
/* A line longer than this is skipped (the bridge bounds its records). */
#define GIMP_AGENT_LOG_MAX_LINE        (256 * 1024)


typedef enum
{
  GIMP_AGENT_PERMISSION_READ_ONLY,
  GIMP_AGENT_PERMISSION_EDIT,
  GIMP_AGENT_PERMISSION_FULL
} GimpAgentPermission;


/*  Strict JSON and display text  */

/* TRUE if @data is one strict RFC 8259 JSON value: UTF-8 without a BOM,
 * no comments or other extensions, no duplicate keys, no NaN/Infinity or
 * numbers out of the double range, no lone surrogates or U+0000, at most
 * 512 levels deep.  Every file of the bridge is checked with this before
 * json-glib sees it; the bridge's strict_json_loads() accepts the same set.
 */
gboolean          gimp_agent_json_check        (const gchar     *data,
                                                gssize           len,
                                                GError         **error);

/* @str as one line of at most @max_chars characters (no limit if <= 0):
 * valid UTF-8, C0 controls and line separators as spaces, DEL/C1
 * controls, bidirectional controls and zero-width characters as U+FFFD,
 * an ellipsis when cut.  Everything taken from the bridge's files goes
 * through this before it is shown.
 */
gchar           * gimp_agent_display_text      (const gchar     *str,
                                                glong            max_chars);


/*  One activity.jsonl record  */

typedef struct _GimpAgentRecord GimpAgentRecord;

struct _GimpAgentRecord
{
  gchar    *ts;          /* as logged, e.g. 2026-12-22T18:03:00+0100   */
  gchar    *client;      /* "name/version", or the peer for events     */
  gchar    *tool;        /* tool name, or the event name for events    */
  gchar    *args;        /* compact one-line summary                   */
  gchar    *result;      /* one-line result or error summary           */
  gchar    *undo_step;   /* undo step label, or NULL                   */
  gchar    *permission;
  gboolean  ok;
  gboolean  is_event;    /* "started", "auth_failed", ...              */
  gdouble   duration_ms; /* < 0 if not logged                          */
};

/* Never NULL for a non-blank line: what cannot be read becomes an
 * "unreadable entry" row (ok FALSE) instead of disappearing.
 */
GimpAgentRecord * gimp_agent_record_parse      (const gchar     *line,
                                                gssize           len);
GimpAgentRecord * gimp_agent_record_new_unreadable
                                               (const gchar     *what,
                                                const gchar     *text);
void              gimp_agent_record_free       (GimpAgentRecord *record);
gchar           * gimp_agent_record_time_label (GimpAgentRecord *record,
                                                const gchar     *today);


/*  Incremental, rotation-aware reader of activity.jsonl  */

typedef struct _GimpAgentLogReader GimpAgentLogReader;

GimpAgentLogReader * gimp_agent_log_reader_new   (const gchar        *path);
void                 gimp_agent_log_reader_free  (GimpAgentLogReader *reader);
const gchar        * gimp_agent_log_reader_get_path
                                                 (GimpAgentLogReader *reader);

/* Reads what was appended since the last call and returns the new
 * records (oldest first; GimpAgentRecord *, owned by the array).
 * Handles the bridge replacing the file (rotation to <path>.1: the rest
 * of the old file is read from there first) and truncation.  Blocking
 * file I/O: call it from a worker thread.  *more is set when the read was
 * capped and another call should follow.
 */
GPtrArray          * gimp_agent_log_reader_poll  (GimpAgentLogReader *reader,
                                                  gboolean           *more,
                                                  GError            **error);


/*  settings.json  */

typedef struct _GimpAgentSettings GimpAgentSettings;

struct _GimpAgentSettings
{
  gboolean             enabled;
  GimpAgentPermission  permission;
  gint                 port;
  gboolean             allow_remote;
  gchar              **export_dirs;
  gchar              **open_dirs;
  gchar              **allowed_hosts;

  /* The file exists but could not be used as a whole (unreadable, not
   * strict JSON, or a known key with a bad value).  The bridge then stays
   * off, so enabled is FALSE too.
   */
  gboolean             invalid;

  /* The whole object as read, so keys this code does not edit (bind,
   * allowed_origins, call_timeout, unknown keys) survive a save; invalid
   * known keys are not kept.
   */
  JsonObject          *object;
};

GimpAgentSettings * gimp_agent_settings_new_default  (void);
GimpAgentSettings * gimp_agent_settings_load         (const gchar        *directory,
                                                      GPtrArray          *warnings);
GimpAgentSettings * gimp_agent_settings_parse        (const gchar        *data,
                                                      gssize              len,
                                                      GPtrArray          *warnings);
gchar             * gimp_agent_settings_to_data      (GimpAgentSettings  *settings,
                                                      GError            **error);
gboolean            gimp_agent_settings_save         (GimpAgentSettings  *settings,
                                                      const gchar        *directory,
                                                      GError            **error);
/* Moves a regular @backup to @backup.1 (one older generation) and removes
 * anything else there, so that @backup can be written fresh.
 */
gboolean            gimp_agent_backup_rotate         (const gchar        *backup,
                                                      GError            **error);
/* Copies settings.json to settings.json.bak (0600, written by rename so
 * a symlinked .bak is replaced, not followed); an older .bak is kept as
 * .bak.1.  TRUE with nothing done if there is no settings.json or it is
 * a symlink.
 */
gboolean            gimp_agent_settings_backup       (const gchar        *directory,
                                                      GError            **error);
/* Whether Preferences should write settings.json: only if the page was
 * edited (@touched), and for an invalid file only if it was also @shown.
 */
gboolean            gimp_agent_settings_needs_save   (GimpAgentSettings  *orig,
                                                      GimpAgentSettings  *edited,
                                                      gboolean            shown,
                                                      gboolean            touched);
gboolean            gimp_agent_settings_equal        (GimpAgentSettings  *a,
                                                      GimpAgentSettings  *b);
void                gimp_agent_settings_free         (GimpAgentSettings  *settings);

const gchar       * gimp_agent_permission_to_string  (GimpAgentPermission permission);
gboolean            gimp_agent_permission_from_string(const gchar        *str,
                                                      GimpAgentPermission *permission);

/* The bridge ignores folder entries that are not absolute or that lie
 * inside the GAIMP configuration folder; NULL if @path is usable, else a
 * translated reason.
 */
const gchar       * gimp_agent_folder_problem        (const gchar        *path,
                                                      const gchar        *gimp_dir);


/*  server.json (written by a running bridge)  */

typedef struct _GimpAgentServerInfo GimpAgentServerInfo;

struct _GimpAgentServerInfo
{
  gchar    *url;
  gchar    *host;
  gchar    *permission;
  gchar    *token_file;
  gint      port;
  gint64    pid;
  gboolean  remote;
  gboolean  running;     /* pid is a live process (best effort) */
};

GimpAgentServerInfo * gimp_agent_server_info_load   (const gchar         *directory);
GimpAgentServerInfo * gimp_agent_server_info_parse  (const gchar         *data,
                                                     gssize               len);
void                  gimp_agent_server_info_free   (GimpAgentServerInfo *info);


/*  Token  */

gboolean   gimp_agent_request_token_regenerate (const gchar  *directory,
                                                GError      **error);
gboolean   gimp_agent_token_regenerate_pending (const gchar  *directory);
