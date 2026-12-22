/* GAIMP - AI-native image editor
 * Copyright (C) 2026 The GAIMP authors
 *
 * gimpagentconnect.h
 * Adding the gaimp-mcp bridge to the configuration of AI agent clients.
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

/* Only GLib, GIO and json-glib, so the config merging can be unit tested
 * against fixture files under a temporary HOME
 * (app/tests/test-agent-connect.c).
 *
 * Every client gets an entry named "gaimp" that runs the gaimp-mcp stdio
 * command.  That command finds the bridge and reads the access token
 * itself, so no token is ever written into a client's configuration.
 */

#define GIMP_AGENT_CONNECT_SERVER_NAME   "gaimp"
#define GIMP_AGENT_CONNECT_BACKUP_SUFFIX ".bak"
/* Seconds a client command (e.g. "claude mcp add") may take. */
#define GIMP_AGENT_CONNECT_TIMEOUT       30
/* Seconds the clients wait for gaimp-mcp to start: the first call may
 * have to start a headless GAIMP.
 */
#define GIMP_AGENT_CONNECT_STARTUP_SEC   120


typedef enum
{
  GIMP_AGENT_CLIENT_CLAUDE_CODE,
  GIMP_AGENT_CLIENT_CODEX,
  GIMP_AGENT_CLIENT_GROK_BUILD,
  GIMP_AGENT_CLIENT_ANTIGRAVITY,
  GIMP_AGENT_CLIENT_GEMINI_CLI,
  GIMP_AGENT_CLIENT_GROK_BOT,
  GIMP_AGENT_CLIENT_XAI_API,
  GIMP_AGENT_N_CLIENTS
} GimpAgentClient;

typedef enum
{
  GIMP_AGENT_CONNECT_COMMAND,  /* run the client's own "mcp add" command  */
  GIMP_AGENT_CONNECT_FILE,     /* merge an entry into its config file     */
  GIMP_AGENT_CONNECT_SNIPPET   /* remote only: show what to set up        */
} GimpAgentConnectMethod;

typedef enum
{
  GIMP_AGENT_CLIENT_NOT_FOUND,  /* neither the program nor its config     */
  GIMP_AGENT_CLIENT_AVAILABLE,  /* found, no gaimp entry                  */
  GIMP_AGENT_CLIENT_CONNECTED,  /* a gaimp entry running this gaimp-mcp   */
  GIMP_AGENT_CLIENT_OTHER,      /* a gaimp entry running something else   */
  GIMP_AGENT_CLIENT_UNREADABLE, /* the config could not be read or edited */
  GIMP_AGENT_CLIENT_REMOTE_ONLY /* cannot run local commands at all       */
} GimpAgentClientState;


/* Where to look.  The defaults come from the environment; the tests
 * point everything into a temporary directory.
 */
typedef struct
{
  gchar *home;             /* HOME                                        */
  gchar *codex_home;       /* CODEX_HOME, or NULL for HOME/.codex         */
  gchar *claude_config_dir;/* CLAUDE_CONFIG_DIR, or NULL for HOME         */
  gchar *path;             /* PATH searched for the client programs       */
  gchar *shim;             /* absolute path of gaimp-mcp, or NULL         */
  gchar *gimp3_directory;  /* GIMP3_DIRECTORY passed on to gaimp-mcp      */
  gchar *fallback_path;    /* searched after PATH (a desktop launch often */
                           /* lacks ~/.local/bin and friends), or NULL    */
} GimpAgentConnectEnv;

typedef struct
{
  GimpAgentClient       client;
  GimpAgentClientState  state;
  gchar                *program;  /* the client program found, or NULL    */
  gchar                *config;   /* the config file GAIMP reads/edits    */
  gchar                *command;  /* command of an existing gaimp entry   */
  gchar                *problem;  /* why the state is UNREADABLE          */
  gboolean              foreign;  /* the gaimp entry was not GAIMP's      */
  gboolean              disabled; /* the gaimp entry is switched off      */
} GimpAgentClientStatus;

typedef enum
{
  GIMP_AGENT_MERGE_NO_TOOL_TIMEOUT = 1 << 0  /* keep the client's default */
} GimpAgentMergeFlags;

/* A planned edit of one config file; nothing is written until
 * gimp_agent_config_change_apply().
 */
typedef struct
{
  gchar    *path;
  gchar    *old_text;  /* NULL if the file does not exist yet             */
  gchar    *new_text;
  gboolean  changed;
} GimpAgentConfigChange;


/* @shim: the gaimp-mcp to connect, found by the caller (or NULL). */
GimpAgentConnectEnv   * gimp_agent_connect_env_new      (const gchar           *shim);
void                    gimp_agent_connect_env_free     (GimpAgentConnectEnv   *env);

const gchar           * gimp_agent_client_name          (GimpAgentClient        client);
const gchar           * gimp_agent_client_id            (GimpAgentClient        client);
const gchar           * gimp_agent_client_program_name  (GimpAgentClient        client);
GimpAgentConnectMethod  gimp_agent_client_method        (GimpAgentClient        client);
const gchar           * gimp_agent_client_doc           (GimpAgentClient        client);

gchar                 * gimp_agent_client_config_path   (GimpAgentClient        client,
                                                         GimpAgentConnectEnv   *env);
GimpAgentClientStatus * gimp_agent_client_status        (GimpAgentClient        client,
                                                         GimpAgentConnectEnv   *env);
void                    gimp_agent_client_status_free   (GimpAgentClientStatus *status);

/* What to set up by hand (always available, also for clients GAIMP can
 * edit itself).  Never contains the token, only where it is stored.
 */
gchar                 * gimp_agent_client_setup_text    (GimpAgentClient        client,
                                                         GimpAgentConnectEnv   *env,
                                                         const gchar           *bridge_url,
                                                         const gchar           *token_file);


/*  The pure merges, on file contents  */

gboolean    gimp_agent_command_is_gaimp     (const gchar  *command);

gchar     * gimp_agent_toml_get_command     (const gchar  *text,
                                             GError      **error);
gchar     * gimp_agent_toml_merge           (const gchar  *text,
                                             const gchar  *command,
                                             const gchar  *gimp3_directory,
                                             gboolean     *changed,
                                             GError      **error);
gchar     * gimp_agent_toml_merge_full      (const gchar         *text,
                                             const gchar         *command,
                                             const gchar         *gimp3_directory,
                                             GimpAgentMergeFlags  flags,
                                             gboolean            *changed,
                                             GError             **error);
gchar     * gimp_agent_toml_remove          (const gchar  *text,
                                             gboolean     *changed,
                                             GError      **error);

gchar     * gimp_agent_json_get_command     (const gchar  *text,
                                             GError      **error);
gchar     * gimp_agent_json_merge           (const gchar  *text,
                                             const gchar  *command,
                                             const gchar  *gimp3_directory,
                                             gboolean     *changed,
                                             GError      **error);
gchar     * gimp_agent_json_remove          (const gchar  *text,
                                             gboolean     *changed,
                                             GError      **error);

/* "-"/"+" lines for what differs between two texts. */
gchar     * gimp_agent_text_diff            (const gchar  *old_text,
                                             const gchar  *new_text);


/*  Config files  */

GimpAgentConfigChange * gimp_agent_config_change_plan  (GimpAgentClient        client,
                                                        GimpAgentConnectEnv   *env,
                                                        gboolean               connect,
                                                        GError               **error);
gboolean                gimp_agent_config_change_apply (GimpAgentConfigChange *change,
                                                        gchar                **backup,
                                                        GError               **error);
void                    gimp_agent_config_change_free  (GimpAgentConfigChange *change);


/*  Client commands  */

/* The argv lists (NULL-terminated, of NULL-terminated argv) that connect
 * or disconnect a GIMP_AGENT_CONNECT_COMMAND client; an empty list if
 * there is nothing to do.
 */
gchar     *** gimp_agent_connect_commands      (GimpAgentClientStatus  *status,
                                                GimpAgentConnectEnv    *env,
                                                gboolean                connect);
void          gimp_agent_connect_commands_free (gchar                ***commands);
gchar       * gimp_agent_connect_commands_display
                                               (gchar                ***commands);

/* Runs the commands one after the other, each with an argv (no shell)
 * and a timeout, stopping at the first failure; the error then carries
 * the command's stderr.
 */
void          gimp_agent_connect_run_async     (gchar                ***commands,
                                                GimpAgentConnectEnv    *env,
                                                guint                   timeout_seconds,
                                                GCancellable           *cancellable,
                                                GAsyncReadyCallback     callback,
                                                gpointer                user_data);
gboolean      gimp_agent_connect_run_finish    (GAsyncResult           *result,
                                                gchar                 **output,
                                                GError                **error);


/*  Client processes  */

/* A command GAIMP started, and everything it starts in turn.  On POSIX
 * this is a process group led by a small keeper process that GAIMP
 * reaps only after it has killed the group, so the group can be
 * signalled safely for as long as the GimpAgentGroup exists, also after
 * the command itself has exited (see gimpagentconnect.c).
 */
typedef struct _GimpAgentGroup GimpAgentGroup;

/* Starts @argv (no shell) the way the client commands above are run:
 * the environment cleaned of GAIMP's own library settings, HOME, PATH
 * (plus the fallback folders), CLAUDE_CONFIG_DIR and CODEX_HOME from
 * @env, and on POSIX in a process group of its own.  On success *@group
 * (which must be NULL) is set; free it with gimp_agent_group_unref().
 * @cwd may be NULL.
 */
GSubprocess *    gimp_agent_process_spawn      (const gchar * const    *argv,
                                                GimpAgentConnectEnv    *env,
                                                GSubprocessFlags        flags,
                                                const gchar            *cwd,
                                                GimpAgentGroup        **group,
                                                GError                **error);

GimpAgentGroup * gimp_agent_group_ref          (GimpAgentGroup         *group);
/* Dropping the last reference sends SIGKILL to whatever is left. */
void             gimp_agent_group_unref        (GimpAgentGroup         *group);
/* SIGTERM to the whole group now, SIGKILL to the whole group one second
 * later (from the main loop; the pending kill keeps its own reference).
 * Called again while that is pending: SIGKILL now.
 */
void             gimp_agent_group_stop         (GimpAgentGroup         *group);
/* Without a main loop, for quitting: SIGTERM to the group, wait up to
 * @timeout_ms for the command to exit, then SIGKILL to the group.
 */
void             gimp_agent_group_terminate    (GimpAgentGroup         *group,
                                                guint                   timeout_ms);
/* TRUE once the group has been killed. */
gboolean         gimp_agent_group_is_ended     (GimpAgentGroup         *group);
/* The process group ID (POSIX), for tests; 0 once ended. */
gint             gimp_agent_group_get_id       (GimpAgentGroup         *group);
