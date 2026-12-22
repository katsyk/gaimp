/* GAIMP - AI-native image editor
 * Copyright (C) 2026 The GAIMP authors
 *
 * gimpagentconnect.c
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

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <stdlib.h>

#include <glib/gstdio.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>

#ifndef G_OS_WIN32
#include <signal.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <glib-unix.h>
#endif

#include "gimpagentbridge.h"
#include "gimpagentconnect.h"

#include "gimp-intl.h"


/* Config files are small; anything much larger is not one.  Claude
 * Code's ~/.claude.json also holds its project history, hence the
 * larger limit for reading it.
 */
#define CONFIG_MAX_BYTES        (4 * 1024 * 1024)
#define CLAUDE_JSON_MAX_BYTES   (64 * 1024 * 1024)
/* Most stderr shown when a client command fails. */
#define STDERR_MAX_CHARS        4000

#define MARKER_COMMENT \
  "# Added by GAIMP (Preferences > AI Agents > Connect an Agent)."

#if defined(O_NOFOLLOW)
#define CONNECT_NOFOLLOW O_NOFOLLOW
#else
#define CONNECT_NOFOLLOW 0
#endif
#if defined(O_NONBLOCK)
#define CONNECT_NONBLOCK O_NONBLOCK
#else
#define CONNECT_NONBLOCK 0
#endif
#if defined(O_CLOEXEC)
#define CONNECT_CLOEXEC O_CLOEXEC
#else
#define CONNECT_CLOEXEC 0
#endif


typedef struct
{
  const gchar            *id;
  const gchar            *name;     /* product names, not translated */
  const gchar            *program;
  GimpAgentConnectMethod  method;
  const gchar            *doc;
} ClientInfo;

static const ClientInfo clients[GIMP_AGENT_N_CLIENTS] =
{
  { "claude-code", "Claude Code",  "claude", GIMP_AGENT_CONNECT_COMMAND,
    "devel-docs/agents/claude-code.md" },
  { "codex",       "Codex",        "codex",  GIMP_AGENT_CONNECT_FILE,
    "devel-docs/agents/codex.md" },
  { "grok-build",  "Grok Build",   "grok",   GIMP_AGENT_CONNECT_FILE,
    "devel-docs/agents/grok-build.md" },
  { "antigravity", "Antigravity",  "agy",    GIMP_AGENT_CONNECT_FILE,
    "devel-docs/agents/antigravity.md" },
  { "gemini-cli",  "Gemini CLI",   "gemini", GIMP_AGENT_CONNECT_FILE,
    "devel-docs/agents/gemini-cli.md" },
  { "grok-bot",    "Grok Bot",     NULL,     GIMP_AGENT_CONNECT_SNIPPET,
    "devel-docs/agents/grok-bot.md" },
  { "xai-api",     "xAI API",      NULL,     GIMP_AGENT_CONNECT_SNIPPET,
    "devel-docs/agents/xai-api.md" },
};


/*  environment  */

static gchar *
env_dup_nonempty (const gchar *name)
{
  const gchar *value = g_getenv (name);

  return (value && *value) ? g_strdup (value) : NULL;
}

/* Where npm, pipx, bun, volta and Homebrew put programs.  GAIMP started
 * from a desktop menu often has none of these on PATH.
 */
static gchar *
default_fallback_path (const gchar *home)
{
  GPtrArray *dirs = g_ptr_array_new_with_free_func (g_free);
  gchar     *path;

#ifdef G_OS_WIN32
  {
    const gchar *appdata = g_getenv ("APPDATA");

    if (appdata && g_path_is_absolute (appdata))
      g_ptr_array_add (dirs, g_build_filename (appdata, "npm", NULL));
  }
#else
  if (home && g_path_is_absolute (home))
    {
      g_ptr_array_add (dirs, g_build_filename (home, ".local", "bin", NULL));
      g_ptr_array_add (dirs, g_build_filename (home, ".npm-global", "bin",
                                               NULL));
      g_ptr_array_add (dirs, g_build_filename (home, ".bun", "bin", NULL));
      g_ptr_array_add (dirs, g_build_filename (home, ".volta", "bin", NULL));
    }
  g_ptr_array_add (dirs, g_strdup ("/opt/homebrew/bin"));
  g_ptr_array_add (dirs, g_strdup ("/usr/local/bin"));
#endif

  g_ptr_array_add (dirs, NULL);
  path = g_strjoinv (G_SEARCHPATH_SEPARATOR_S, (gchar **) dirs->pdata);
  g_ptr_array_free (dirs, TRUE);

  return path;
}

GimpAgentConnectEnv *
gimp_agent_connect_env_new (const gchar *shim)
{
  GimpAgentConnectEnv *env = g_slice_new0 (GimpAgentConnectEnv);

  env->home              = g_strdup (g_get_home_dir ());
  env->codex_home        = env_dup_nonempty ("CODEX_HOME");
  env->claude_config_dir = env_dup_nonempty ("CLAUDE_CONFIG_DIR");
  env->path              = env_dup_nonempty ("PATH");
  env->shim              = g_strdup (shim);
  env->gimp3_directory   = env_dup_nonempty ("GIMP3_DIRECTORY");
  env->fallback_path     = default_fallback_path (env->home);

  return env;
}

void
gimp_agent_connect_env_free (GimpAgentConnectEnv *env)
{
  if (! env)
    return;

  g_free (env->home);
  g_free (env->codex_home);
  g_free (env->claude_config_dir);
  g_free (env->path);
  g_free (env->shim);
  g_free (env->gimp3_directory);
  g_free (env->fallback_path);

  g_slice_free (GimpAgentConnectEnv, env);
}

#ifdef G_OS_WIN32
static const gchar *program_suffixes[] = { "", ".exe", ".cmd", ".bat", NULL };
#else
static const gchar *program_suffixes[] = { "", NULL };
#endif

/* A program found outside PATH is only used if nobody but its owner
 * (the user, or root) could have put it there.
 */
static gboolean
trusted_fallback (const gchar *dir,
                  const gchar *file)
{
#ifndef G_OS_WIN32
  const gchar *paths[] = { file, dir };
  gint         i;

  for (i = 0; i < G_N_ELEMENTS (paths); i++)
    {
      GStatBuf st;

      if (g_stat (paths[i], &st) != 0)
        return FALSE;
      if (i == 0 && ! S_ISREG (st.st_mode))
        return FALSE;
      if (st.st_uid != getuid () && st.st_uid != 0)
        return FALSE;
      if (st.st_mode & (S_IWGRP | S_IWOTH))
        return FALSE;
    }
#endif

  return TRUE;
}

static gchar *
find_in (const gchar *path,
         const gchar *program,
         gboolean     fallback)
{
  gchar **dirs;
  gchar  *found = NULL;
  gint    i;

  if (! path)
    return NULL;

  dirs = g_strsplit (path, G_SEARCHPATH_SEPARATOR_S, -1);

  for (i = 0; dirs[i] && ! found; i++)
    {
      gint s;

      if (! *dirs[i] || ! g_path_is_absolute (dirs[i]))
        continue;

      for (s = 0; program_suffixes[s] && ! found; s++)
        {
          gchar *name      = g_strconcat (program, program_suffixes[s], NULL);
          gchar *candidate = g_build_filename (dirs[i], name, NULL);

          g_free (name);

          if (g_file_test (candidate, G_FILE_TEST_IS_EXECUTABLE) &&
              ! g_file_test (candidate, G_FILE_TEST_IS_DIR) &&
              (! fallback || trusted_fallback (dirs[i], candidate)))
            found = candidate;
          else
            g_free (candidate);
        }
    }

  g_strfreev (dirs);

  return found;
}

/* g_find_program_in_path() with an explicit search path, then the
 * usual per-user install folders.
 */
static gchar *
find_program (GimpAgentConnectEnv *env,
              const gchar         *program)
{
  gchar *found;

  if (! program)
    return NULL;

  found = find_in (env->path, program, FALSE);
  if (! found)
    found = find_in (env->fallback_path, program, TRUE);

  return found;
}


/*  clients  */

const gchar *
gimp_agent_client_name (GimpAgentClient client)
{
  g_return_val_if_fail (client < GIMP_AGENT_N_CLIENTS, NULL);

  return clients[client].name;
}

const gchar *
gimp_agent_client_id (GimpAgentClient client)
{
  g_return_val_if_fail (client < GIMP_AGENT_N_CLIENTS, NULL);

  return clients[client].id;
}

const gchar *
gimp_agent_client_program_name (GimpAgentClient client)
{
  g_return_val_if_fail (client < GIMP_AGENT_N_CLIENTS, NULL);

  return clients[client].program;
}

GimpAgentConnectMethod
gimp_agent_client_method (GimpAgentClient client)
{
  g_return_val_if_fail (client < GIMP_AGENT_N_CLIENTS,
                        GIMP_AGENT_CONNECT_SNIPPET);

  return clients[client].method;
}

const gchar *
gimp_agent_client_doc (GimpAgentClient client)
{
  g_return_val_if_fail (client < GIMP_AGENT_N_CLIENTS, NULL);

  return clients[client].doc;
}

static gboolean
is_file (const gchar *path)
{
  return g_file_test (path, G_FILE_TEST_EXISTS);
}

static gboolean
is_dir (const gchar *path)
{
  return g_file_test (path, G_FILE_TEST_IS_DIR);
}

gchar *
gimp_agent_client_config_path (GimpAgentClient      client,
                               GimpAgentConnectEnv *env)
{
  g_return_val_if_fail (env != NULL && env->home != NULL, NULL);

  switch (client)
    {
    case GIMP_AGENT_CLIENT_CLAUDE_CODE:
      return g_build_filename (env->claude_config_dir ?
                               env->claude_config_dir : env->home,
                               ".claude.json", NULL);

    case GIMP_AGENT_CLIENT_CODEX:
      if (env->codex_home)
        return g_build_filename (env->codex_home, "config.toml", NULL);
      return g_build_filename (env->home, ".codex", "config.toml", NULL);

    case GIMP_AGENT_CLIENT_GROK_BUILD:
      return g_build_filename (env->home, ".grok", "config.toml", NULL);

    case GIMP_AGENT_CLIENT_ANTIGRAVITY:
      {
        /* Antigravity reads ~/.gemini/config/mcp_config.json; older
         * releases used ~/.gemini/antigravity/mcp_config.json.  Edit the
         * one that exists, the current one if both or neither do.
         */
        gchar *current = g_build_filename (env->home, ".gemini", "config",
                                           "mcp_config.json", NULL);
        gchar *legacy  = g_build_filename (env->home, ".gemini",
                                           "antigravity", "mcp_config.json",
                                           NULL);
        gchar *current_dir = g_path_get_dirname (current);
        gchar *legacy_dir  = g_path_get_dirname (legacy);
        gchar *result;

        if (is_file (current))
          result = g_strdup (current);
        else if (is_file (legacy))
          result = g_strdup (legacy);
        else if (is_dir (legacy_dir) && ! is_dir (current_dir))
          result = g_strdup (legacy);
        else
          result = g_strdup (current);

        g_free (current);
        g_free (legacy);
        g_free (current_dir);
        g_free (legacy_dir);

        return result;
      }

    case GIMP_AGENT_CLIENT_GEMINI_CLI:
      return g_build_filename (env->home, ".gemini", "settings.json", NULL);

    default:
      return NULL;
    }
}

/* Whether the client looks installed even without its program in PATH
 * (e.g. Antigravity is an app, not always a command).
 */
static gboolean
client_config_dir_exists (GimpAgentClient      client,
                          GimpAgentConnectEnv *env)
{
  gchar    *dir = NULL;
  gboolean  found;

  switch (client)
    {
    case GIMP_AGENT_CLIENT_CLAUDE_CODE:
      dir = g_build_filename (env->claude_config_dir ?
                              env->claude_config_dir : env->home,
                              ".claude", NULL);
      break;

    case GIMP_AGENT_CLIENT_CODEX:
      dir = env->codex_home ? g_strdup (env->codex_home) :
                              g_build_filename (env->home, ".codex", NULL);
      break;

    case GIMP_AGENT_CLIENT_GROK_BUILD:
      dir = g_build_filename (env->home, ".grok", NULL);
      break;

    case GIMP_AGENT_CLIENT_ANTIGRAVITY:
      {
        gchar *legacy = g_build_filename (env->home, ".gemini", "antigravity",
                                          NULL);

        dir   = g_build_filename (env->home, ".gemini", "config", NULL);
        found = is_dir (dir) || is_dir (legacy);

        g_free (legacy);
        g_free (dir);

        return found;
      }

    case GIMP_AGENT_CLIENT_GEMINI_CLI:
      /* ~/.gemini alone is also made by Antigravity. */
      dir = g_build_filename (env->home, ".gemini", "settings.json", NULL);
      break;

    default:
      return FALSE;
    }

  found = g_file_test (dir, G_FILE_TEST_EXISTS);
  g_free (dir);

  return found;
}


/*  reading files  */

/* Reads a config file without following a symlink.  Returns FALSE with
 * *contents == NULL and no error if it does not exist.
 */
static gboolean
read_config (const gchar  *path,
             gsize         max_bytes,
             gchar       **contents,
             GError      **error)
{
  GStatBuf  st;
  GString  *data;
  gboolean  success = FALSE;
#ifndef G_OS_WIN32
  struct stat fst;
  gint      fd;
#endif

  *contents = NULL;

  if (g_lstat (path, &st) != 0)
    {
      gint err = errno;

      if (err != ENOENT)
        g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (err),
                     _("Could not read '%s': %s"), path, g_strerror (err));

      return FALSE;
    }

#ifdef S_ISLNK
  if (S_ISLNK (st.st_mode))
    {
      g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
                   _("'%s' is a symbolic link.  GAIMP does not edit linked "
                     "configuration files; add the entry by hand."), path);
      return FALSE;
    }
#endif

#ifdef G_OS_WIN32
  {
    gsize len = 0;

    if (! g_file_get_contents (path, contents, &len, error))
      return FALSE;

    if (len > max_bytes || memchr (*contents, '\0', len))
      {
        g_clear_pointer (contents, g_free);
        g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
                     _("'%s' is not a text configuration file."), path);
        return FALSE;
      }

    return TRUE;
  }
#else
  fd = g_open (path,
               O_RDONLY | CONNECT_NOFOLLOW | CONNECT_NONBLOCK |
               CONNECT_CLOEXEC,
               0);
  if (fd < 0)
    {
      gint err = errno;

      g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (err),
                   _("Could not read '%s': %s"), path, g_strerror (err));
      return FALSE;
    }

  if (fstat (fd, &fst) != 0 || ! S_ISREG (fst.st_mode) ||
      (gsize) fst.st_size > max_bytes)
    {
      g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
                   _("'%s' is not a text configuration file."), path);
      g_close (fd, NULL);
      return FALSE;
    }

  data = g_string_sized_new ((gsize) fst.st_size + 1);

  while (data->len <= max_bytes)
    {
      gchar  buf[8192];
      gssize n = read (fd, buf, sizeof (buf));

      if (n < 0 && errno == EINTR)
        continue;

      if (n < 0)
        {
          gint err = errno;

          g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (err),
                       _("Could not read '%s': %s"), path, g_strerror (err));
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

  if (success &&
      (data->len > max_bytes || memchr (data->str, '\0', data->len) ||
       ! g_utf8_validate (data->str, data->len, NULL)))
    {
      g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
                   _("'%s' is not a text configuration file."), path);
      success = FALSE;
    }

  if (! success)
    {
      g_string_free (data, TRUE);
      return FALSE;
    }

  *contents = g_string_free (data, FALSE);

  return TRUE;
#endif
}


/*  TOML: a line-based editor for the [mcp_servers.gaimp] table  */

/* Codex and Grok Build keep their MCP servers in TOML.  GAIMP does not
 * rewrite the whole file: it finds the [mcp_servers.gaimp] table and
 * changes only the keys it owns (command, args, env), so other entries,
 * comments and formatting stay as they are.  Anything it cannot place
 * with certainty (gaimp defined as an inline or dotted table, twice,
 * as an array of tables...) is an error, and the user is shown the
 * snippet instead.
 */

typedef enum
{
  TOML_OTHER,   /* blank or comment                                      */
  TOML_HEADER,  /* [table] or [[array]]                                  */
  TOML_KEY,     /* key = value (the value may continue on more lines)    */
  TOML_CONT     /* continuation of a multi-line value                    */
} TomlKind;

typedef struct
{
  TomlKind   kind;
  gchar    **path;     /* header: table path; key: dotted key (owned)    */
  gboolean   array;    /* header is [[...]]                              */
  gint       section;  /* index of the governing header, -1 for the root */
  gint       end;      /* key: last line of its value                    */
  gchar     *value;    /* key: one-line value without comment, or NULL   */
} TomlLine;

typedef struct
{
  GPtrArray *text;     /* gchar *, the lines without line ends           */
  TomlLine  *lines;
  gint       n_lines;
  gboolean   crlf;
  gboolean   final_newline;
} TomlDoc;

typedef enum
{
  STR_NONE,
  STR_BASIC,
  STR_LITERAL,
  STR_ML_BASIC,
  STR_ML_LITERAL
} StrState;

static void
toml_doc_free (TomlDoc *doc)
{
  gint i;

  for (i = 0; i < doc->n_lines; i++)
    {
      g_strfreev (doc->lines[i].path);
      g_free (doc->lines[i].value);
    }

  g_free (doc->lines);
  g_ptr_array_unref (doc->text);
  g_free (doc);
}

static gboolean
toml_bare_char (gchar c)
{
  return g_ascii_isalnum (c) || c == '_' || c == '-';
}

static const gchar *
skip_ws (const gchar *p)
{
  while (*p == ' ' || *p == '\t')
    p++;

  return p;
}

/* Parses one basic ("...") or literal ('...') single-line string at
 * *p; returns the unescaped value and moves *p past it.
 */
static gchar *
toml_parse_string (const gchar **p)
{
  const gchar *s = *p;
  GString     *out;

  if (*s == '\'')
    {
      const gchar *end;

      if (g_str_has_prefix (s, "'''"))
        return NULL;

      end = strchr (s + 1, '\'');
      if (! end)
        return NULL;

      *p = end + 1;

      return g_strndup (s + 1, end - s - 1);
    }

  if (*s != '"' || g_str_has_prefix (s, "\"\"\""))
    return NULL;

  out = g_string_new (NULL);

  for (s++; *s && *s != '"'; s++)
    {
      if ((guchar) *s < 0x20 && *s != '\t')
        break;

      if (*s != '\\')
        {
          g_string_append_c (out, *s);
          continue;
        }

      s++;
      switch (*s)
        {
        case 'b':  g_string_append_c (out, '\b'); break;
        case 't':  g_string_append_c (out, '\t'); break;
        case 'n':  g_string_append_c (out, '\n'); break;
        case 'f':  g_string_append_c (out, '\f'); break;
        case 'r':  g_string_append_c (out, '\r'); break;
        case 'e':  g_string_append_c (out, '\033'); break;
        case '"':  g_string_append_c (out, '"'); break;
        case '\\': g_string_append_c (out, '\\'); break;
        case 'u':
        case 'U':
          {
            gint     digits = (*s == 'u') ? 4 : 8;
            gunichar c      = 0;
            gint     i;

            for (i = 0; i < digits; i++)
              {
                if (! g_ascii_isxdigit (s[1]))
                  goto fail;
                c = c * 16 + g_ascii_xdigit_value (s[1]);
                s++;
              }

            if (! g_unichar_validate (c) || c == 0)
              goto fail;

            g_string_append_unichar (out, c);
          }
          break;

        default:
          goto fail;
        }
    }

  if (*s != '"')
    goto fail;

  *p = s + 1;

  return g_string_free (out, FALSE);

 fail:
  g_string_free (out, TRUE);

  return NULL;
}

/* Parses a dotted key ("a.b", "a . 'b'", "\"a\".b") at *p. */
static gchar **
toml_parse_key (const gchar **p)
{
  GPtrArray   *segs = g_ptr_array_new_with_free_func (g_free);
  const gchar *s    = *p;

  while (TRUE)
    {
      gchar *seg = NULL;

      s = skip_ws (s);

      if (*s == '"' || *s == '\'')
        {
          seg = toml_parse_string (&s);
        }
      else if (toml_bare_char (*s))
        {
          const gchar *start = s;

          while (toml_bare_char (*s))
            s++;

          seg = g_strndup (start, s - start);
        }

      if (! seg)
        {
          g_ptr_array_unref (segs);
          return NULL;
        }

      g_ptr_array_add (segs, seg);

      s = skip_ws (s);

      if (*s != '.')
        break;

      s++;
    }

  g_ptr_array_add (segs, NULL);
  *p = s;

  return (gchar **) g_ptr_array_free (segs, FALSE);
}

/* Scans value text from p, updating the string state and bracket depth
 * across lines.  Returns the offset where a comment starts (or the end).
 */
static gboolean
toml_scan_value (const gchar *p,
                 StrState    *state,
                 gint        *depth,
                 gsize       *value_end)
{
  const gchar *start = p;

  while (*p)
    {
      switch (*state)
        {
        case STR_NONE:
          if (*p == '#')
            {
              *value_end = p - start;
              return TRUE;
            }
          else if (g_str_has_prefix (p, "\"\"\""))
            {
              *state = STR_ML_BASIC;
              p += 2;
            }
          else if (g_str_has_prefix (p, "'''"))
            {
              *state = STR_ML_LITERAL;
              p += 2;
            }
          else if (*p == '"')
            *state = STR_BASIC;
          else if (*p == '\'')
            *state = STR_LITERAL;
          else if (*p == '[' || *p == '{')
            (*depth)++;
          else if (*p == ']' || *p == '}')
            {
              if (--(*depth) < 0)
                return FALSE;
            }
          break;

        case STR_BASIC:
          if (*p == '\\' && p[1])
            p++;
          else if (*p == '"')
            *state = STR_NONE;
          break;

        case STR_LITERAL:
          if (*p == '\'')
            *state = STR_NONE;
          break;

        case STR_ML_BASIC:
          if (*p == '\\' && p[1])
            p++;
          else if (g_str_has_prefix (p, "\"\"\""))
            {
              /* Up to two more quotes belong to the string. */
              while (p[3] == '"')
                p++;
              p += 2;
              *state = STR_NONE;
            }
          break;

        case STR_ML_LITERAL:
          if (g_str_has_prefix (p, "'''"))
            {
              while (p[3] == '\'')
                p++;
              p += 2;
              *state = STR_NONE;
            }
          break;
        }

      p++;
    }

  /* One-line strings cannot run past the end of the line. */
  if (*state == STR_BASIC || *state == STR_LITERAL)
    return FALSE;

  *value_end = p - start;

  return TRUE;
}

static TomlDoc *
toml_doc_parse (const gchar  *text,
                GError      **error)
{
  TomlDoc   *doc;
  gchar    **split;
  gint       i;
  gint       section = -1;
  gint       key     = -1;
  StrState   state   = STR_NONE;
  gint       depth   = 0;

  doc       = g_new0 (TomlDoc, 1);
  doc->text = g_ptr_array_new_with_free_func (g_free);
  doc->crlf = strstr (text, "\r\n") != NULL;

  split = g_strsplit (text, "\n", -1);

  for (i = 0; split[i]; i++)
    {
      gchar *line = split[i];
      gsize  len  = strlen (line);

      /* The empty piece after the last newline is not a line. */
      if (! split[i + 1] && len == 0)
        {
          doc->final_newline = (i > 0);
          break;
        }

      if (len > 0 && line[len - 1] == '\r')
        line[len - 1] = '\0';

      g_ptr_array_add (doc->text, g_strdup (line));
    }

  g_strfreev (split);

  doc->n_lines = doc->text->len;
  doc->lines   = g_new0 (TomlLine, MAX (doc->n_lines, 1));

  for (i = 0; i < doc->n_lines; i++)
    {
      const gchar *line = g_ptr_array_index (doc->text, i);
      const gchar *p    = skip_ws (line);
      TomlLine    *l    = &doc->lines[i];
      gsize        value_len;

      l->section = section;

      if (key >= 0)
        {
          /* Inside a value that continues from an earlier line. */
          l->kind = TOML_CONT;

          if (! toml_scan_value (line, &state, &depth, &value_len))
            goto bad;

          if (state == STR_NONE && depth == 0)
            {
              doc->lines[key].end = i;
              key = -1;
            }

          continue;
        }

      if (*p == '\0' || *p == '#')
        {
          l->kind = TOML_OTHER;
        }
      else if (*p == '[')
        {
          gboolean array = (p[1] == '[');

          p += array ? 2 : 1;

          l->kind  = TOML_HEADER;
          l->array = array;
          l->path  = toml_parse_key (&p);

          if (! l->path)
            goto bad;

          p = skip_ws (p);

          if (*p++ != ']' || (array && *p++ != ']'))
            goto bad;

          p = skip_ws (p);

          if (*p != '\0' && *p != '#')
            goto bad;

          section = i;
          l->section = i;
        }
      else
        {
          const gchar *value;

          l->kind = TOML_KEY;
          l->path = toml_parse_key (&p);
          l->end  = i;

          if (! l->path || *p != '=')
            goto bad;

          value = skip_ws (p + 1);
          state = STR_NONE;
          depth = 0;

          if (*value == '\0' || *value == '#')
            goto bad;

          if (! toml_scan_value (value, &state, &depth, &value_len))
            goto bad;

          if (state == STR_NONE && depth == 0)
            {
              gchar *v = g_strndup (value, value_len);

              l->value = g_strstrip (v);
            }
          else
            {
              key = i;
            }
        }
    }

  if (key >= 0)
    {
      i = key;
      goto bad;
    }

  return doc;

 bad:
  g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
               _("Line %d could not be read as TOML."), i + 1);
  toml_doc_free (doc);

  return NULL;
}

/* TRUE if @path starts with the segments in @prefix. */
static gboolean
path_has_prefix (gchar       **path,
                 const gchar  *prefix[])
{
  gint i;

  for (i = 0; prefix[i]; i++)
    if (! path || ! path[i] || strcmp (path[i], prefix[i]) != 0)
      return FALSE;

  return TRUE;
}

static gboolean
path_equal (gchar       **path,
            const gchar  *other[])
{
  return path_has_prefix (path, other) &&
         path[g_strv_length ((gchar **) other)] == NULL;
}

static const gchar *mcp_servers_path[] = { "mcp_servers", NULL };
static const gchar *gaimp_path[]       = { "mcp_servers",
                                           GIMP_AGENT_CONNECT_SERVER_NAME,
                                           NULL };

static GError *
toml_unsupported (gint line)
{
  return g_error_new (G_FILE_ERROR, G_FILE_ERROR_INVAL,
                      _("Line %d defines the \"gaimp\" server in a way "
                        "GAIMP does not edit (an inline or dotted table, or "
                        "twice).  Change it by hand."),
                      line + 1);
}

/* Finds the [mcp_servers.gaimp] header; -1 if there is none.  Fails if
 * gaimp is (also) defined in some other way.
 */
static gboolean
toml_locate (TomlDoc  *doc,
             gint     *main_header,
             GError  **error)
{
  gint i;

  *main_header = -1;

  for (i = 0; i < doc->n_lines; i++)
    {
      TomlLine *l = &doc->lines[i];

      if (l->kind == TOML_HEADER)
        {
          if (path_has_prefix (l->path, gaimp_path) ||
              (l->array && path_equal (l->path, mcp_servers_path)))
            {
              if (l->array ||
                  (path_equal (l->path, gaimp_path) && *main_header >= 0))
                {
                  g_propagate_error (error, toml_unsupported (i));
                  return FALSE;
                }

              if (path_equal (l->path, gaimp_path))
                *main_header = i;
            }
        }
      else if (l->kind == TOML_KEY)
        {
          gchar    **table = l->section >= 0 ?
                             doc->lines[l->section].path : NULL;
          gboolean   bad   = FALSE;

          if (! table)
            {
              /* mcp_servers.gaimp... = or mcp_servers = { ... } */
              bad = path_has_prefix (l->path, gaimp_path) ||
                    path_equal (l->path, mcp_servers_path);
            }
          else if (path_equal (table, mcp_servers_path))
            {
              bad = strcmp (l->path[0], GIMP_AGENT_CONNECT_SERVER_NAME) == 0;
            }

          if (bad)
            {
              g_propagate_error (error, toml_unsupported (i));
              return FALSE;
            }
        }
    }

  /* A [mcp_servers.gaimp.env] without [mcp_servers.gaimp] is unusual
   * enough not to guess.
   */
  if (*main_header < 0)
    for (i = 0; i < doc->n_lines; i++)
      if (doc->lines[i].kind == TOML_HEADER &&
          path_has_prefix (doc->lines[i].path, gaimp_path))
        {
          g_propagate_error (error, toml_unsupported (i));
          return FALSE;
        }

  return TRUE;
}

/* The key line in the table whose header is at @header, or -1. */
static gint
toml_find_key (TomlDoc     *doc,
               gint         header,
               const gchar *name,
               gboolean    *dotted)
{
  gint i;

  *dotted = FALSE;

  for (i = header + 1; i < doc->n_lines; i++)
    {
      TomlLine *l = &doc->lines[i];

      if (l->kind == TOML_HEADER)
        break;

      if (l->kind == TOML_KEY && strcmp (l->path[0], name) == 0)
        {
          if (l->path[1])
            *dotted = TRUE;
          else
            return i;
        }
    }

  return -1;
}

static gchar *
toml_quote (const gchar *str)
{
  GString     *out = g_string_new ("\"");
  const gchar *p;

  for (p = str; *p; p++)
    {
      guchar c = (guchar) *p;

      if (c == '"' || c == '\\')
        {
          g_string_append_c (out, '\\');
          g_string_append_c (out, c);
        }
      else if (c < 0x20 || c == 0x7f)
        {
          g_string_append_printf (out, "\\u%04X", c);
        }
      else
        {
          g_string_append_c (out, c);
        }
    }

  g_string_append_c (out, '"');

  return g_string_free (out, FALSE);
}

static gchar *
toml_doc_join (TomlDoc *doc)
{
  const gchar *eol = doc->crlf ? "\r\n" : "\n";
  GString     *out = g_string_new (NULL);
  guint        i;

  for (i = 0; i < doc->text->len; i++)
    {
      g_string_append (out, g_ptr_array_index (doc->text, i));

      if (i + 1 < doc->text->len || doc->final_newline)
        g_string_append (out, eol);
    }

  return g_string_free (out, FALSE);
}

/* A UTF-8 byte order mark at the start of a config file is skipped on
 * reading and written back.
 */
#define UTF8_BOM "\xef\xbb\xbf"

static const gchar *
skip_bom (const gchar *text,
          gboolean    *bom)
{
  *bom = g_str_has_prefix (text, UTF8_BOM);

  return *bom ? text + strlen (UTF8_BOM) : text;
}

static gchar *
add_bom (gchar    *text,
         gboolean  bom)
{
  gchar *result;

  if (! bom || ! text)
    return text;

  result = g_strconcat (UTF8_BOM, text, NULL);
  g_free (text);

  return result;
}

gboolean
gimp_agent_command_is_gaimp (const gchar *command)
{
  gchar       *base;
  gchar       *dot;
  gboolean     result;

  if (! command || ! *command)
    return FALSE;

  base = g_path_get_basename (command);
  dot  = strrchr (base, '.');

  if (dot && (g_ascii_strcasecmp (dot, ".exe") == 0 ||
              g_ascii_strcasecmp (dot, ".cmd") == 0 ||
              g_ascii_strcasecmp (dot, ".bat") == 0 ||
              g_ascii_strcasecmp (dot, ".py")  == 0))
    *dot = '\0';

  result = g_ascii_strcasecmp (base, "gaimp-mcp") == 0;
  g_free (base);

  return result;
}

static gboolean
entry_is_gaimp (const gchar *old_command,
                const gchar *command)
{
  return (old_command && command && strcmp (old_command, command) == 0) ||
         gimp_agent_command_is_gaimp (old_command);
}

static GError *
foreign_entry_error (const gchar *old_command)
{
  return g_error_new (G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                      _("This \"gaimp\" entry wasn't added by GAIMP (it "
                        "runs %s)."),
                      old_command && *old_command ? old_command :
                                                    _("no local command"));
}

/* The command and the enabled flag of [mcp_servers.gaimp]. */
static gboolean
toml_get_entry (TomlDoc   *doc,
                gint       header,
                gchar    **command,
                gboolean  *disabled)
{
  gint     key;
  gboolean dotted;

  *command = NULL;
  if (disabled)
    *disabled = FALSE;

  if (header < 0)
    return FALSE;

  key = toml_find_key (doc, header, "command", &dotted);

  if (key >= 0 && doc->lines[key].value)
    {
      const gchar *p = doc->lines[key].value;

      *command = toml_parse_string (&p);
      if (*command && *skip_ws (p) != '\0')
        g_clear_pointer (command, g_free);
    }

  /* An entry without a readable command is still an entry. */
  if (! *command)
    *command = g_strdup ("");

  key = toml_find_key (doc, header, "enabled", &dotted);

  if (disabled && key >= 0 && doc->lines[key].value)
    *disabled = (strcmp (doc->lines[key].value, "false") == 0);

  return TRUE;
}

static gchar *
toml_get_command_full (const gchar  *text,
                       gboolean     *disabled,
                       GError      **error)
{
  TomlDoc     *doc;
  gint         header;
  gchar       *command = NULL;
  gboolean     bom;

  g_return_val_if_fail (text != NULL, NULL);

  if (disabled)
    *disabled = FALSE;

  doc = toml_doc_parse (skip_bom (text, &bom), error);
  if (! doc)
    return NULL;

  if (toml_locate (doc, &header, error))
    toml_get_entry (doc, header, &command, disabled);

  toml_doc_free (doc);

  return command;
}

gchar *
gimp_agent_toml_get_command (const gchar  *text,
                             GError      **error)
{
  return toml_get_command_full (text, NULL, error);
}

typedef struct
{
  gint   start;   /* first line replaced (or the insert position)   */
  gint   end;     /* last line replaced; start - 1 for an insertion */
  gchar *text;    /* the new line, or NULL to delete                */
} TomlEdit;

static gint
toml_edit_compare (gconstpointer a,
                   gconstpointer b)
{
  const TomlEdit *ea = a;
  const TomlEdit *eb = b;

  /* Bottom up, so earlier line numbers stay valid. */
  return eb->start - ea->start;
}

static void
toml_apply_edits (TomlDoc *doc,
                  GArray  *edits)
{
  guint i;

  g_array_sort (edits, toml_edit_compare);

  for (i = 0; i < edits->len; i++)
    {
      TomlEdit *e = &g_array_index (edits, TomlEdit, i);

      if (e->end >= e->start)
        g_ptr_array_remove_range (doc->text, e->start, e->end - e->start + 1);

      if (e->text)
        g_ptr_array_insert (doc->text, e->start, e->text);
    }
}

static gboolean
toml_line_blank (TomlDoc *doc,
                 gint     i)
{
  return *skip_ws (g_ptr_array_index (doc->text, i)) == '\0';
}

/* Drops every [mcp_servers.gaimp...] table from @doc->text (the line
 * index in @doc->lines is stale afterwards).
 */
static void
toml_drop_gaimp (TomlDoc *doc)
{
  gboolean *drop = g_new0 (gboolean, MAX (doc->n_lines, 1));
  gint      i;

  for (i = 0; i < doc->n_lines; i++)
    {
      gint last;
      gint j;

      if (doc->lines[i].kind != TOML_HEADER ||
          ! path_has_prefix (doc->lines[i].path, gaimp_path))
        continue;

      /* The table runs to its last key; comments and blank lines after
       * that belong to whatever follows.
       */
      last = i;
      for (j = i + 1; j < doc->n_lines; j++)
        {
          if (doc->lines[j].kind == TOML_HEADER)
            break;
          if (doc->lines[j].kind != TOML_OTHER)
            last = j;
        }

      for (j = i; j <= last; j++)
        drop[j] = TRUE;

      /* GAIMP's own comment, and a blank line before the table when
       * removing it would leave two in a row.
       */
      j = i - 1;
      if (j >= 0)
        {
          gchar *prev = g_strstrip (g_strdup (g_ptr_array_index (doc->text,
                                                                 j)));

          if (strcmp (prev, MARKER_COMMENT) == 0)
            drop[j--] = TRUE;

          g_free (prev);
        }
      if (j >= 0 && toml_line_blank (doc, j) &&
          (last + 1 >= doc->n_lines || toml_line_blank (doc, last + 1)))
        drop[j] = TRUE;
    }

  for (i = doc->n_lines - 1; i >= 0; i--)
    if (drop[i])
      g_ptr_array_remove_index (doc->text, i);

  g_free (drop);
}

/* Merges GIMP3_DIRECTORY into the inline table @value, keeping the other
 * keys as they are written; a NULL @directory removes it.  Returns @value
 * itself (copied) if nothing changes, NULL if it is not an inline table
 * of strings.
 */
static gchar *
toml_env_merge (const gchar *value,
                const gchar *directory)
{
  GPtrArray   *pairs = g_ptr_array_new_with_free_func (g_free);
  const gchar *p     = skip_ws (value);
  gchar       *quoted;
  gchar       *joined;
  gchar       *result;
  gint         found = -1;
  gboolean     same  = FALSE;

  if (*p++ != '{')
    goto fail;

  p = skip_ws (p);

  if (*p != '}')
    while (TRUE)
      {
        const gchar  *start = p;
        gchar       **key   = toml_parse_key (&p);
        gchar        *str;

        if (! key || key[1] || *p != '=')
          {
            g_strfreev (key);
            goto fail;
          }

        p   = skip_ws (p + 1);
        str = toml_parse_string (&p);

        if (! str)
          {
            g_strfreev (key);
            goto fail;
          }

        if (strcmp (key[0], "GIMP3_DIRECTORY") == 0)
          {
            if (found >= 0)
              {
                g_strfreev (key);
                g_free (str);
                goto fail;
              }

            found = pairs->len;
            same  = (g_strcmp0 (str, directory) == 0);
          }

        g_ptr_array_add (pairs, g_strndup (start, p - start));
        g_strfreev (key);
        g_free (str);

        p = skip_ws (p);

        if (*p == ',')
          {
            p = skip_ws (p + 1);
            continue;
          }

        if (*p == '}')
          break;

        goto fail;
      }

  if (*skip_ws (p + 1) != '\0')
    goto fail;

  if (same || (! directory && found < 0))
    {
      g_ptr_array_unref (pairs);
      return g_strdup (value);
    }

  if (! directory)
    {
      g_ptr_array_remove_index (pairs, found);
      g_ptr_array_add (pairs, NULL);

      joined = g_strjoinv (", ", (gchar **) pairs->pdata);
      result = *joined ? g_strdup_printf ("{ %s }", joined) : g_strdup ("{}");

      g_free (joined);
      g_ptr_array_unref (pairs);

      return result;
    }

  quoted = toml_quote (directory);

  if (found >= 0)
    {
      g_free (g_ptr_array_index (pairs, found));
      g_ptr_array_index (pairs, found) =
        g_strdup_printf ("GIMP3_DIRECTORY = %s", quoted);
    }
  else
    {
      g_ptr_array_add (pairs, g_strdup_printf ("GIMP3_DIRECTORY = %s",
                                               quoted));
    }

  g_free (quoted);
  g_ptr_array_add (pairs, NULL);

  joined = g_strjoinv (", ", (gchar **) pairs->pdata);
  result = g_strdup_printf ("{ %s }", joined);

  g_free (joined);
  g_ptr_array_unref (pairs);

  return result;

 fail:
  g_ptr_array_unref (pairs);

  return NULL;
}

/* Sets (or, for a NULL @directory, removes) GIMP3_DIRECTORY in the
 * [mcp_servers.gaimp.env] table whose header is at @env_header, adding
 * the edits to @edits.  The table's other variables are kept.  FALSE if
 * the variable is written in a form GAIMP does not edit.
 */
static gboolean
toml_env_table_merge (TomlDoc     *doc,
                      gint         env_header,
                      const gchar *directory,
                      GArray      *edits,
                      GError     **error)
{
  gint     insert = env_header;
  gint     found  = -1;
  gint     i;
  TomlEdit edit;

  for (i = env_header + 1; i < doc->n_lines; i++)
    {
      TomlLine *l = &doc->lines[i];

      if (l->kind == TOML_HEADER)
        break;

      if (l->kind != TOML_KEY)
        continue;

      insert = l->end;

      if (strcmp (l->path[0], "GIMP3_DIRECTORY") == 0)
        {
          if (l->path[1] || found >= 0)
            {
              g_propagate_error (error, toml_unsupported (i));
              return FALSE;
            }

          found = i;
        }
    }

  if (found >= 0)
    {
      const gchar *p   = doc->lines[found].value;
      gchar       *str = p ? toml_parse_string (&p) : NULL;

      if (! str || *skip_ws (p) != '\0')
        {
          g_free (str);
          g_propagate_error (error, toml_unsupported (found));
          return FALSE;
        }

      if (g_strcmp0 (str, directory) == 0)
        {
          g_free (str);
          return TRUE;
        }

      g_free (str);
    }
  else if (! directory)
    {
      return TRUE;
    }

  if (found >= 0)
    {
      edit.start = found;
      edit.end   = doc->lines[found].end;
    }
  else
    {
      /* After the table's last key: an insertion. */
      edit.start = insert + 1;
      edit.end   = insert;
    }

  if (directory)
    {
      gchar *quoted = toml_quote (directory);

      edit.text = g_strdup_printf ("GIMP3_DIRECTORY = %s", quoted);
      g_free (quoted);
    }
  else
    {
      edit.text = NULL;
    }

  g_array_append_val (edits, edit);

  return TRUE;
}

gchar *
gimp_agent_toml_merge (const gchar  *text,
                       const gchar  *command,
                       const gchar  *gimp3_directory,
                       gboolean     *changed,
                       GError      **error)
{
  return gimp_agent_toml_merge_full (text, command, gimp3_directory, 0,
                                     changed, error);
}

gchar *
gimp_agent_toml_merge_full (const gchar         *text,
                            const gchar         *command,
                            const gchar         *gimp3_directory,
                            GimpAgentMergeFlags  flags,
                            gboolean            *changed,
                            GError             **error)
{
  TomlDoc  *doc;
  gint      header;
  gchar    *result;
  gchar    *quoted;
  gchar    *env = NULL;
  gchar    *old_command = NULL;
  gboolean  bom;
  gboolean  tool_timeout = ! (flags & GIMP_AGENT_MERGE_NO_TOOL_TIMEOUT);

  g_return_val_if_fail (text != NULL, NULL);
  g_return_val_if_fail (command != NULL, NULL);
  g_return_val_if_fail (changed != NULL, NULL);

  *changed = FALSE;

  text = skip_bom (text, &bom);

  doc = toml_doc_parse (text, error);
  if (! doc)
    return NULL;

  if (! toml_locate (doc, &header, error))
    {
      toml_doc_free (doc);
      return NULL;
    }

  if (header >= 0)
    {
      toml_get_entry (doc, header, &old_command, NULL);

      if (! entry_is_gaimp (old_command, command))
        {
          gchar *stripped;

          /* Someone else's "gaimp" entry: rebuilt from scratch, so that
           * none of its settings (enabled = false, cwd, args...) are left.
           */
          toml_drop_gaimp (doc);
          stripped = toml_doc_join (doc);
          toml_doc_free (doc);
          g_free (old_command);

          result = gimp_agent_toml_merge_full (stripped, command,
                                               gimp3_directory, flags,
                                               changed, error);
          g_free (stripped);

          if (result)
            *changed = TRUE;

          return add_bom (result, bom);
        }

      g_free (old_command);
    }

  quoted = toml_quote (command);

  if (gimp3_directory)
    {
      gchar *dir = toml_quote (gimp3_directory);

      env = g_strdup_printf ("{ GIMP3_DIRECTORY = %s }", dir);
      g_free (dir);
    }

  if (header < 0)
    {
      /* Append a new table. */
      if (doc->text->len > 0)
        {
          const gchar *last = g_ptr_array_index (doc->text,
                                                 doc->text->len - 1);

          if (*skip_ws (last) != '\0')
            g_ptr_array_add (doc->text, g_strdup (""));
        }

      g_ptr_array_add (doc->text, g_strdup (MARKER_COMMENT));
      g_ptr_array_add (doc->text, g_strdup ("[mcp_servers.gaimp]"));
      g_ptr_array_add (doc->text, g_strdup_printf ("command = %s", quoted));
      g_ptr_array_add (doc->text, g_strdup ("args = []"));
      if (env)
        g_ptr_array_add (doc->text, g_strdup_printf ("env = %s", env));
      g_ptr_array_add (doc->text,
                       g_strdup_printf ("startup_timeout_sec = %d",
                                        GIMP_AGENT_CONNECT_STARTUP_SEC));
      if (tool_timeout)
        g_ptr_array_add (doc->text,
                         g_strdup_printf ("tool_timeout_sec = %d",
                                          GIMP_AGENT_CONNECT_STARTUP_SEC));

      doc->final_newline = TRUE;
      *changed = TRUE;
    }
  else
    {
      enum { ALWAYS, IF_MISSING, IF_PRESENT };
      struct
      {
        const gchar *name;
        gchar       *value;
        gint         when;
      } keys[] =
      {
        { "command",             g_strdup (quoted),                  ALWAYS     },
        { "args",                g_strdup ("[]"),                    ALWAYS     },
        { "env",                 g_strdup (env),                     ALWAYS     },
        { "enabled",             g_strdup ("true"),                  IF_PRESENT },
        { "startup_timeout_sec", g_strdup_printf ("%d",
                                   GIMP_AGENT_CONNECT_STARTUP_SEC),  IF_MISSING },
        { "tool_timeout_sec",    tool_timeout ?
                                 g_strdup_printf ("%d",
                                   GIMP_AGENT_CONNECT_STARTUP_SEC) :
                                 NULL,                               IF_MISSING },
      };
      const gchar *env_path[] = { "mcp_servers",
                                  GIMP_AGENT_CONNECT_SERVER_NAME,
                                  "env", NULL };
      GArray      *replace = g_array_new (FALSE, FALSE, sizeof (TomlEdit));
      GArray      *below   = g_array_new (FALSE, FALSE, sizeof (TomlEdit));
      GPtrArray   *append  = g_ptr_array_new ();
      gint         insert  = header + 1;
      gint         env_header = -1;
      gint         i;
      guint        k;
      gboolean     failed  = FALSE;

      /* New keys go after the last key of the table. */
      for (i = header + 1; i < doc->n_lines; i++)
        {
          if (doc->lines[i].kind == TOML_HEADER)
            break;
          if (doc->lines[i].kind == TOML_KEY)
            insert = doc->lines[i].end + 1;
        }

      /* The variables may be in an [mcp_servers.gaimp.env] table of
       * their own (as older GAIMP-like setups and hand edits write
       * them); GIMP3_DIRECTORY is then merged there.
       */
      for (i = header + 1; i < doc->n_lines; i++)
        if (doc->lines[i].kind == TOML_HEADER &&
            path_equal (doc->lines[i].path, env_path))
          {
            env_header = i;
            break;
          }

      for (k = 0; k < G_N_ELEMENTS (keys) && ! failed; k++)
        {
          gboolean dotted;
          gint     line;
          gboolean is_env = strcmp (keys[k].name, "env") == 0;

          if (is_env && env_header >= 0)
            {
              line = toml_find_key (doc, header, "env", &dotted);

              /* env = ... as well as [mcp_servers.gaimp.env]. */
              if (line >= 0 || dotted)
                {
                  g_propagate_error (error, toml_unsupported (env_header));
                  failed = TRUE;
                }
              else if (! toml_env_table_merge (doc, env_header,
                                               gimp3_directory, below,
                                               error))
                {
                  failed = TRUE;
                }

              continue;
            }

          /* Without a directory an existing env still loses a stale
           * GIMP3_DIRECTORY; none is added.
           */
          if (! keys[k].value && ! is_env)
            continue;

          line = toml_find_key (doc, header, keys[k].name, &dotted);

          if (is_env && ! keys[k].value && line < 0)
            continue;

          if (dotted && is_env && ! keys[k].value)
            {
              /* env.X = "..." without a directory to set: left alone. */
              continue;
            }
          else if (dotted)
            {
              /* e.g. env.GIMP3_DIRECTORY = "..." */
              g_propagate_error (error, toml_unsupported (header));
              failed = TRUE;
            }
          else if (line >= 0)
            {
              TomlEdit edit;

              if (keys[k].when == IF_MISSING)
                continue;

              if (is_env)
                {
                  /* The user's own variables are kept. */
                  gchar *merged = NULL;

                  if (doc->lines[line].value)
                    merged = toml_env_merge (doc->lines[line].value,
                                             gimp3_directory);

                  if (! merged)
                    {
                      g_propagate_error (error, toml_unsupported (line));
                      failed = TRUE;
                      continue;
                    }

                  g_free (keys[k].value);
                  keys[k].value = merged;
                }

              if (g_strcmp0 (doc->lines[line].value, keys[k].value) == 0)
                continue;

              edit.start = line;
              edit.end   = doc->lines[line].end;
              edit.text  = g_strdup_printf ("%s = %s",
                                            keys[k].name, keys[k].value);
              g_array_append_val (replace, edit);
            }
          else if (keys[k].when != IF_PRESENT)
            {
              g_ptr_array_add (append,
                               g_strdup_printf ("%s = %s",
                                                keys[k].name, keys[k].value));
            }
        }

      for (k = 0; k < G_N_ELEMENTS (keys); k++)
        g_free (keys[k].value);

      if (! failed && (replace->len > 0 || append->len > 0 || below->len > 0))
        {
          /* Edits in [mcp_servers.gaimp.env] are below the main table:
           * first.  The insertion point is below every replaced line of
           * the main table, so insert next; then replace bottom up.
           */
          toml_apply_edits (doc, below);
          g_array_set_size (below, 0);

          for (k = append->len; k > 0; k--)
            g_ptr_array_insert (doc->text, insert,
                                g_ptr_array_index (append, k - 1));
          g_ptr_array_set_size (append, 0);

          toml_apply_edits (doc, replace);
          g_array_set_size (replace, 0);

          *changed = TRUE;
        }

      for (k = 0; k < replace->len; k++)
        g_free (g_array_index (replace, TomlEdit, k).text);
      for (k = 0; k < below->len; k++)
        g_free (g_array_index (below, TomlEdit, k).text);
      g_array_free (below, TRUE);
      for (k = 0; k < append->len; k++)
        g_free (g_ptr_array_index (append, k));

      g_array_free (replace, TRUE);
      g_ptr_array_free (append, TRUE);

      if (failed)
        {
          g_free (quoted);
          g_free (env);
          toml_doc_free (doc);
          return NULL;
        }
    }

  result = toml_doc_join (doc);

  g_free (quoted);
  g_free (env);
  toml_doc_free (doc);

  return add_bom (result, bom);
}

gchar *
gimp_agent_toml_remove (const gchar  *text,
                        gboolean     *changed,
                        GError      **error)
{
  TomlDoc  *doc;
  gint      header;
  gchar    *result;
  gchar    *old_command = NULL;
  gboolean  bom;

  g_return_val_if_fail (text != NULL, NULL);
  g_return_val_if_fail (changed != NULL, NULL);

  *changed = FALSE;

  doc = toml_doc_parse (skip_bom (text, &bom), error);
  if (! doc)
    return NULL;

  if (! toml_locate (doc, &header, error))
    {
      toml_doc_free (doc);
      return NULL;
    }

  if (header < 0)
    {
      toml_doc_free (doc);
      return g_strdup (text);
    }

  toml_get_entry (doc, header, &old_command, NULL);

  if (! gimp_agent_command_is_gaimp (old_command))
    {
      g_propagate_error (error, foreign_entry_error (old_command));
      g_free (old_command);
      toml_doc_free (doc);
      return NULL;
    }

  g_free (old_command);

  toml_drop_gaimp (doc);

  *changed = TRUE;
  result   = toml_doc_join (doc);
  toml_doc_free (doc);

  return add_bom (result, bom);
}


/*  JSON: mcpServers.gaimp  */

/* Antigravity's mcp_config.json and Gemini CLI's settings.json are
 * JSON.  The file is checked and parsed, then only the bytes of the
 * "gaimp" entry (or the place where it goes) are replaced, so the rest
 * of the file stays exactly as it was: numbers, escapes, indentation.
 * Files with comments or other extensions are refused (they could not
 * be edited without guessing).
 */

static JsonNode *
json_parse_config (const gchar  *text,
                   GError      **error)
{
  JsonParser *parser;
  JsonNode   *root;
  GError     *strict = NULL;

  if (strspn (text, " \t\r\n") == strlen (text))
    {
      /* json_node_take_object(), so the node holds the only ref. */
      root = json_node_alloc ();
      json_node_init (root, JSON_NODE_OBJECT);
      json_node_take_object (root, json_object_new ());
      return root;
    }

  if (! gimp_agent_json_check (text, -1, &strict))
    {
      g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
                   _("The file is not plain JSON (%s), so GAIMP leaves it "
                     "alone.  Add the entry by hand."),
                   strict->message);
      g_clear_error (&strict);
      return NULL;
    }

  parser = json_parser_new ();

  if (! json_parser_load_from_data (parser, text, -1, error))
    {
      g_object_unref (parser);
      return NULL;
    }

  root = json_parser_steal_root (parser);
  g_object_unref (parser);

  if (! root || ! JSON_NODE_HOLDS_OBJECT (root))
    {
      g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
                   _("The file does not hold a JSON object."));
      g_clear_pointer (&root, json_node_unref);
      return NULL;
    }

  return root;
}

/* mcpServers of @root, or NULL; an error if it is not an object. */
static JsonObject *
json_get_servers (JsonNode  *root,
                  GError   **error)
{
  JsonObject *object = json_node_get_object (root);
  JsonNode   *servers;

  servers = json_object_get_member (object, "mcpServers");

  if (! servers)
    return NULL;

  if (! JSON_NODE_HOLDS_OBJECT (servers))
    {
      g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
                   _("\"mcpServers\" is not a JSON object."));
      return NULL;
    }

  return json_node_get_object (servers);
}

static const gchar *
json_entry_command (JsonNode *entry)
{
  if (entry && JSON_NODE_HOLDS_OBJECT (entry))
    {
      JsonObject *obj = json_node_get_object (entry);
      JsonNode   *cmd = json_object_get_member (obj, "command");

      if (cmd && JSON_NODE_HOLDS_VALUE (cmd) &&
          json_node_get_value_type (cmd) == G_TYPE_STRING)
        return json_node_get_string (cmd);
    }

  return "";
}

static gboolean
json_entry_disabled (JsonNode *entry)
{
  if (entry && JSON_NODE_HOLDS_OBJECT (entry))
    {
      JsonObject *obj = json_node_get_object (entry);
      JsonNode   *dis = json_object_get_member (obj, "disabled");

      if (dis && JSON_NODE_HOLDS_VALUE (dis) &&
          json_node_get_value_type (dis) == G_TYPE_BOOLEAN)
        return json_node_get_boolean (dis);
    }

  return FALSE;
}

static gchar *
json_get_command_full (const gchar  *text,
                       gboolean     *disabled,
                       GError      **error)
{
  JsonNode   *root;
  JsonObject *servers;
  JsonNode   *entry;
  GError     *my_error = NULL;
  gchar      *command  = NULL;
  gboolean    bom;

  g_return_val_if_fail (text != NULL, NULL);

  if (disabled)
    *disabled = FALSE;

  root = json_parse_config (skip_bom (text, &bom), error);
  if (! root)
    return NULL;

  servers = json_get_servers (root, &my_error);
  entry   = servers ? json_object_get_member (servers,
                                              GIMP_AGENT_CONNECT_SERVER_NAME)
                    : NULL;

  if (my_error)
    g_propagate_error (error, my_error);
  else if (entry)
    {
      command = g_strdup (json_entry_command (entry));
      if (disabled)
        *disabled = json_entry_disabled (entry);
    }

  json_node_unref (root);

  return command;
}

gchar *
gimp_agent_json_get_command (const gchar  *text,
                             GError      **error)
{
  return json_get_command_full (text, NULL, error);
}


/* A small scanner over text that json_parse_config() accepted, giving
 * the byte offsets of object members.
 */

typedef struct
{
  gchar *key;        /* decoded                                   */
  gsize  key_start;  /* the opening quote of the key              */
  gsize  val_start;
  gsize  val_end;    /* one past the value                        */
} JsonMember;

static gsize
js_ws (const gchar *s,
       gsize        i)
{
  while (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')
    i++;

  return i;
}

/* @i is at the opening quote; returns one past the closing one. */
static gsize
js_string_end (const gchar *s,
               gsize        i)
{
  for (i++; s[i] && s[i] != '"'; i++)
    if (s[i] == '\\' && s[i + 1])
      i++;

  return s[i] ? i + 1 : i;
}

static gsize
js_value_end (const gchar *s,
              gsize        i)
{
  if (s[i] == '"')
    return js_string_end (s, i);

  if (s[i] == '{' || s[i] == '[')
    {
      gint depth = 0;

      while (s[i])
        {
          if (s[i] == '"')
            {
              i = js_string_end (s, i);
              continue;
            }

          if (s[i] == '{' || s[i] == '[')
            depth++;
          else if (s[i] == '}' || s[i] == ']')
            depth--;

          i++;

          if (depth == 0)
            break;
        }

      return i;
    }

  while (s[i] && ! strchr (",}] \t\r\n", s[i]))
    i++;

  return i;
}

static gchar *
js_decode_key (const gchar *s,
               gsize        start,
               gsize        end)
{
  gchar    *raw = g_strndup (s + start, end - start);
  JsonNode *node;
  gchar    *key;

  if (! strchr (raw, '\\'))
    {
      key = g_strndup (raw + 1, strlen (raw) - 2);
      g_free (raw);
      return key;
    }

  node = json_from_string (raw, NULL);
  key  = g_strdup (node && JSON_NODE_HOLDS_VALUE (node) ?
                   json_node_get_string (node) : "");
  if (node)
    json_node_unref (node);
  g_free (raw);

  return key;
}

static void
js_member_clear (gpointer data)
{
  g_free (((JsonMember *) data)->key);
}

/* The members of the object whose '{' is at @open; *close is set to the
 * offset of its '}'.
 */
static GArray *
js_members (const gchar *s,
            gsize        open,
            gsize       *close)
{
  GArray *members = g_array_new (FALSE, FALSE, sizeof (JsonMember));
  gsize   i       = js_ws (s, open + 1);

  g_array_set_clear_func (members, js_member_clear);

  while (s[i] == '"')
    {
      JsonMember m;
      gsize      end = js_string_end (s, i);

      m.key       = js_decode_key (s, i, end);
      m.key_start = i;

      i = js_ws (s, end);
      if (s[i] == ':')
        i++;
      m.val_start = js_ws (s, i);
      m.val_end   = js_value_end (s, m.val_start);

      g_array_append_val (members, m);

      i = js_ws (s, m.val_end);
      if (s[i] == ',')
        i = js_ws (s, i + 1);
    }

  *close = i;

  return members;
}

static JsonMember *
js_find (GArray      *members,
         const gchar *key)
{
  guint i;

  for (i = 0; i < members->len; i++)
    {
      JsonMember *m = &g_array_index (members, JsonMember, i);

      if (strcmp (m->key, key) == 0)
        return m;
    }

  return NULL;
}

/* The whitespace before @pos on its line, or NULL if something else is
 * there too.
 */
static gchar *
js_line_indent (const gchar *s,
                gsize        pos)
{
  gsize start = pos;

  while (start > 0 && s[start - 1] != '\n')
    start--;

  if (strspn (s + start, " \t") < pos - start)
    return NULL;

  return g_strndup (s + start, pos - start);
}

static gchar *
js_quote (const gchar *str)
{
  GString     *out = g_string_new ("\"");
  const gchar *p;

  for (p = str; *p; p = g_utf8_next_char (p))
    {
      gunichar c = g_utf8_get_char (p);

      switch (c)
        {
        case '"':  g_string_append (out, "\\\""); break;
        case '\\': g_string_append (out, "\\\\"); break;
        case '\b': g_string_append (out, "\\b");  break;
        case '\f': g_string_append (out, "\\f");  break;
        case '\n': g_string_append (out, "\\n");  break;
        case '\r': g_string_append (out, "\\r");  break;
        case '\t': g_string_append (out, "\\t");  break;
        default:
          if (c < 0x20 || c == 0x2028 || c == 0x2029 || c == 0x7f)
            g_string_append_printf (out, "\\u%04x", c);
          else
            g_string_append_unichar (out, c);
        }
    }

  g_string_append_c (out, '"');

  return g_string_free (out, FALSE);
}

typedef struct
{
  const gchar *nl;       /* "\n", "\r\n", or NULL for one line          */
  const gchar *unit;     /* one level of indentation                   */
} JsonStyle;

/* Writes an object of (key, raw value text) pairs at @indent. */
static void
js_render_object (GString     *out,
                  GPtrArray   *pairs,
                  const gchar *indent,
                  JsonStyle   *style)
{
  guint i;

  if (pairs->len == 0)
    {
      g_string_append (out, "{}");
      return;
    }

  g_string_append_c (out, '{');

  for (i = 0; i < pairs->len; i += 2)
    {
      gchar *key = js_quote (g_ptr_array_index (pairs, i));

      if (i > 0)
        g_string_append_c (out, ',');

      if (style->nl)
        g_string_append_printf (out, "%s%s%s", style->nl, indent, style->unit);
      else if (i > 0)
        g_string_append_c (out, ' ');

      g_string_append_printf (out, "%s: %s", key,
                              (gchar *) g_ptr_array_index (pairs, i + 1));
      g_free (key);
    }

  if (style->nl)
    g_string_append_printf (out, "%s%s", style->nl, indent);

  g_string_append_c (out, '}');
}

static void
js_pairs_set (GPtrArray   *pairs,
              const gchar *key,
              gchar       *value)
{
  guint i;

  for (i = 0; i < pairs->len; i += 2)
    if (strcmp (g_ptr_array_index (pairs, i), key) == 0)
      {
        g_free (g_ptr_array_index (pairs, i + 1));
        g_ptr_array_index (pairs, i + 1) = value;
        return;
      }

  g_ptr_array_add (pairs, g_strdup (key));
  g_ptr_array_add (pairs, value);
}

/* The text of GAIMP's entry, to be written at @indent.  For GAIMP's own
 * entry (@s and @old given) the other members are kept as written.
 */
static gchar *
js_render_entry (const gchar *s,
                 JsonMember  *old,
                 JsonNode    *old_node,
                 const gchar *command,
                 const gchar *gimp3_directory,
                 const gchar *indent,
                 JsonStyle   *style)
{
  GPtrArray *pairs = g_ptr_array_new_with_free_func (g_free);
  GString   *out   = g_string_new (NULL);
  gchar     *inner = g_strconcat (indent, style->unit, NULL);
  guint      i;

  if (old && s[old->val_start] == '{')
    {
      GArray *members;
      gsize   close;

      members = js_members (s, old->val_start, &close);

      for (i = 0; i < members->len; i++)
        {
          JsonMember  *m = &g_array_index (members, JsonMember, i);
          const gchar *k = m->key;

          /* Exactly one transport: drop remote ones; and it should run. */
          if (! strcmp (k, "url") || ! strcmp (k, "httpUrl") ||
              ! strcmp (k, "serverUrl") || ! strcmp (k, "headers") ||
              ! strcmp (k, "type") ||
              (! strcmp (k, "disabled") && json_entry_disabled (old_node)))
            continue;

          if (! strcmp (k, "env") && gimp3_directory &&
              s[m->val_start] == '{')
            {
              GPtrArray *env = g_ptr_array_new_with_free_func (g_free);
              GArray    *vars;
              GString   *text = g_string_new (NULL);
              gsize      env_close;
              guint      j;

              vars = js_members (s, m->val_start, &env_close);
              for (j = 0; j < vars->len; j++)
                {
                  JsonMember *v = &g_array_index (vars, JsonMember, j);

                  g_ptr_array_add (env, g_strdup (v->key));
                  g_ptr_array_add (env, g_strndup (s + v->val_start,
                                                   v->val_end - v->val_start));
                }
              g_array_free (vars, TRUE);

              js_pairs_set (env, "GIMP3_DIRECTORY",
                            js_quote (gimp3_directory));
              js_render_object (text, env, inner, style);
              g_ptr_array_unref (env);

              g_ptr_array_add (pairs, g_strdup (k));
              g_ptr_array_add (pairs, g_string_free (text, FALSE));
              continue;
            }

          g_ptr_array_add (pairs, g_strdup (k));
          g_ptr_array_add (pairs, g_strndup (s + m->val_start,
                                             m->val_end - m->val_start));
        }

      g_array_free (members, TRUE);
    }

  js_pairs_set (pairs, "command", js_quote (command));
  js_pairs_set (pairs, "args", g_strdup ("[]"));

  if (gimp3_directory)
    {
      gboolean has_env = FALSE;

      for (i = 0; i < pairs->len; i += 2)
        if (strcmp (g_ptr_array_index (pairs, i), "env") == 0)
          has_env = TRUE;

      if (! has_env)
        {
          GPtrArray *env  = g_ptr_array_new_with_free_func (g_free);
          GString   *text = g_string_new (NULL);

          g_ptr_array_add (env, g_strdup ("GIMP3_DIRECTORY"));
          g_ptr_array_add (env, js_quote (gimp3_directory));
          js_render_object (text, env, inner, style);
          g_ptr_array_unref (env);

          js_pairs_set (pairs, "env", g_string_free (text, FALSE));
        }
    }

  js_render_object (out, pairs, indent, style);

  g_ptr_array_unref (pairs);
  g_free (inner);

  return g_string_free (out, FALSE);
}

/* Indentation style of the file: the unit is taken from the first
 * member of the root object.
 */
static void
js_style (const gchar *s,
          GArray      *root_members,
          JsonStyle   *style)
{
  style->nl   = strstr (s, "\r\n") ? "\r\n" : "\n";
  style->unit = "  ";

  if (root_members->len > 0)
    {
      JsonMember *first  = &g_array_index (root_members, JsonMember, 0);
      gchar      *indent = js_line_indent (s, first->key_start);

      if (! indent)
        style->nl = NULL;
      else if (indent[0] == '\t')
        style->unit = "\t";
      else if (strlen (indent) == 4)
        style->unit = "    ";

      g_free (indent);
    }
  else if (! strchr (s, '\n'))
    {
      style->nl = (*s ? NULL : "\n");
    }
}

static gchar *
js_splice (const gchar *s,
           gsize        start,
           gsize        end,
           const gchar *insert)
{
  GString *out = g_string_new_len (s, start);

  g_string_append (out, insert);
  g_string_append (out, s + end);

  return g_string_free (out, FALSE);
}

/* Inserts "key": value as the last member of the object whose members
 * and closing offset are given; @indent is that object's indentation.
 */
static gchar *
js_insert_member (const gchar *s,
                  gsize        open,
                  GArray      *members,
                  gsize        close,
                  const gchar *key,
                  const gchar *value,
                  const gchar *indent,
                  JsonStyle   *style)
{
  gchar *quoted = js_quote (key);
  gchar *text;
  gchar *result;

  if (members->len > 0)
    {
      JsonMember *last = &g_array_index (members, JsonMember,
                                         members->len - 1);
      gchar      *own  = js_line_indent (s, last->key_start);

      if (style->nl && own)
        text = g_strdup_printf (",%s%s%s: %s", style->nl, own, quoted, value);
      else
        text = g_strdup_printf (", %s: %s", quoted, value);

      result = js_splice (s, last->val_end, last->val_end, text);
      g_free (own);
    }
  else
    {
      if (style->nl)
        text = g_strdup_printf ("%s%s%s%s: %s%s%s", style->nl, indent,
                                style->unit, quoted, value,
                                style->nl, indent);
      else
        text = g_strdup_printf ("%s: %s", quoted, value);

      result = js_splice (s, open + 1, close, text);
    }

  g_free (text);
  g_free (quoted);

  return result;
}

/* The indentation of the line holding the member's key, or "". */
static gchar *
js_member_indent (const gchar *s,
                  JsonMember  *m)
{
  gchar *indent = m ? js_line_indent (s, m->key_start) : NULL;

  return indent ? indent : g_strdup ("");
}

static GError *
json_edit_failed (void)
{
  return g_error_new (G_FILE_ERROR, G_FILE_ERROR_INVAL,
                      _("GAIMP could not edit the file without changing "
                        "other settings.  Add the entry by hand."));
}

gchar *
gimp_agent_json_merge (const gchar  *text,
                       const gchar  *command,
                       const gchar  *gimp3_directory,
                       gboolean     *changed,
                       GError      **error)
{
  JsonNode    *root;
  JsonObject  *servers;
  JsonNode    *old_entry = NULL;
  GError      *my_error  = NULL;
  gchar       *result    = NULL;
  const gchar *s;
  GArray      *root_members;
  GArray      *server_members = NULL;
  JsonMember  *servers_member;
  JsonMember  *gaimp_member = NULL;
  JsonStyle    style;
  gsize        root_open;
  gsize        root_close;
  gsize        servers_close = 0;
  gboolean     bom;
  gboolean     owned;

  g_return_val_if_fail (text != NULL, NULL);
  g_return_val_if_fail (command != NULL, NULL);
  g_return_val_if_fail (changed != NULL, NULL);

  *changed = FALSE;

  s    = skip_bom (text, &bom);
  root = json_parse_config (s, error);
  if (! root)
    return NULL;

  servers = json_get_servers (root, &my_error);
  if (my_error)
    {
      g_propagate_error (error, my_error);
      json_node_unref (root);
      return NULL;
    }

  if (servers)
    old_entry = json_object_get_member (servers,
                                        GIMP_AGENT_CONNECT_SERVER_NAME);

  owned = old_entry && entry_is_gaimp (json_entry_command (old_entry),
                                       command);

  if (strspn (s, " \t\r\n") == strlen (s))
    {
      /* An empty file. */
      JsonStyle  blank = { "\n", "  " };
      gchar     *entry;

      entry  = js_render_entry (NULL, NULL, NULL, command, gimp3_directory,
                                "    ", &blank);
      result = g_strdup_printf ("{\n  \"mcpServers\": {\n"
                                "    \"%s\": %s\n  }\n}\n",
                                GIMP_AGENT_CONNECT_SERVER_NAME, entry);
      g_free (entry);
      json_node_unref (root);
      *changed = TRUE;

      return add_bom (result, bom);
    }

  root_open    = js_ws (s, 0);
  root_members = js_members (s, root_open, &root_close);
  js_style (s, root_members, &style);

  servers_member = js_find (root_members, "mcpServers");

  if (servers_member)
    {
      server_members = js_members (s, servers_member->val_start,
                                   &servers_close);
      gaimp_member   = js_find (server_members,
                                GIMP_AGENT_CONNECT_SERVER_NAME);
    }

  if ((servers_member != NULL) != (servers != NULL) ||
      (gaimp_member != NULL) != (old_entry != NULL))
    {
      g_propagate_error (error, json_edit_failed ());
    }
  else if (gaimp_member)
    {
      gchar *indent = js_member_indent (s, gaimp_member);
      gchar *entry;

      entry = js_render_entry (owned ? s : NULL,
                               owned ? gaimp_member : NULL, old_entry,
                               command, gimp3_directory, indent, &style);
      result = js_splice (s, gaimp_member->val_start, gaimp_member->val_end,
                          entry);
      g_free (entry);
      g_free (indent);
    }
  else if (servers_member)
    {
      gchar *indent = js_member_indent (s, servers_member);
      gchar *inner  = server_members->len > 0 ?
                      js_member_indent (s, &g_array_index (server_members,
                                                           JsonMember, 0)) :
                      g_strconcat (indent, style.unit, NULL);
      gchar *entry;

      entry  = js_render_entry (NULL, NULL, NULL, command, gimp3_directory,
                                inner, &style);
      result = js_insert_member (s, servers_member->val_start,
                                 server_members, servers_close,
                                 GIMP_AGENT_CONNECT_SERVER_NAME, entry,
                                 indent, &style);
      g_free (entry);
      g_free (inner);
      g_free (indent);
    }
  else
    {
      gchar   *indent = root_members->len > 0 ?
                        js_member_indent (s, &g_array_index (root_members,
                                                             JsonMember, 0)) :
                        g_strdup (style.unit);
      gchar   *inner  = g_strconcat (indent, style.unit, NULL);
      gchar   *entry;
      gchar   *key    = js_quote (GIMP_AGENT_CONNECT_SERVER_NAME);
      gchar   *value;
      gchar   *outer  = g_strndup (indent,
                                   MAX (0, (gssize) strlen (indent) -
                                           (gssize) strlen (style.unit)));

      entry = js_render_entry (NULL, NULL, NULL, command, gimp3_directory,
                               inner, &style);
      if (style.nl)
        value = g_strdup_printf ("{%s%s%s: %s%s%s}", style.nl, inner, key,
                                 entry, style.nl, indent);
      else
        value = g_strdup_printf ("{%s: %s}", key, entry);

      result = js_insert_member (s, root_open, root_members, root_close,
                                 "mcpServers", value, outer, &style);
      g_free (outer);
      g_free (value);
      g_free (key);
      g_free (entry);
      g_free (inner);
      g_free (indent);
    }

  /* The new entry, as it will be read back. */
  if (result)
    {
      JsonNode   *check = json_parse_config (result, NULL);
      JsonObject *srv   = check ? json_get_servers (check, NULL) : NULL;
      JsonNode   *entry = srv ? json_object_get_member (srv,
                                                        GIMP_AGENT_CONNECT_SERVER_NAME)
                              : NULL;

      if (! entry ||
          strcmp (json_entry_command (entry), command) != 0 ||
          json_entry_disabled (entry))
        {
          g_clear_pointer (&result, g_free);
          g_propagate_error (error, json_edit_failed ());
        }
      else if (old_entry && json_node_equal (old_entry, entry))
        {
          /* Already GAIMP's entry, as written: nothing changes. */
          g_free (result);
          result = g_strdup (s);
        }
      else
        {
          *changed = TRUE;
        }

      if (check)
        json_node_unref (check);
    }

  if (server_members)
    g_array_free (server_members, TRUE);
  g_array_free (root_members, TRUE);
  json_node_unref (root);

  return add_bom (result, bom);
}

gchar *
gimp_agent_json_remove (const gchar  *text,
                        gboolean     *changed,
                        GError      **error)
{
  JsonNode    *root;
  JsonObject  *servers;
  JsonNode    *old_entry = NULL;
  GError      *my_error  = NULL;
  gchar       *result    = NULL;
  const gchar *s;
  gboolean     bom;

  g_return_val_if_fail (text != NULL, NULL);
  g_return_val_if_fail (changed != NULL, NULL);

  *changed = FALSE;

  s    = skip_bom (text, &bom);
  root = json_parse_config (s, error);
  if (! root)
    return NULL;

  servers = json_get_servers (root, &my_error);

  if (servers)
    old_entry = json_object_get_member (servers,
                                        GIMP_AGENT_CONNECT_SERVER_NAME);

  if (my_error)
    {
      g_propagate_error (error, my_error);
    }
  else if (! old_entry)
    {
      result = g_strdup (text);
    }
  else if (! gimp_agent_command_is_gaimp (json_entry_command (old_entry)))
    {
      g_propagate_error (error,
                         foreign_entry_error (json_entry_command (old_entry)));
    }
  else
    {
      GArray     *root_members;
      GArray     *members;
      JsonMember *srv;
      gsize       close;
      guint       i;

      root_members = js_members (s, js_ws (s, 0), &close);
      srv          = js_find (root_members, "mcpServers");
      members      = srv ? js_members (s, srv->val_start, &close) : NULL;

      for (i = 0; members && i < members->len; i++)
        {
          JsonMember *m = &g_array_index (members, JsonMember, i);

          if (strcmp (m->key, GIMP_AGENT_CONNECT_SERVER_NAME) != 0)
            continue;

          if (members->len == 1)
            result = js_splice (s, srv->val_start + 1, close, "");
          else if (i + 1 < members->len)
            result = js_splice (s, m->key_start,
                                g_array_index (members, JsonMember,
                                               i + 1).key_start, "");
          else
            result = js_splice (s, g_array_index (members, JsonMember,
                                                  i - 1).val_end,
                                m->val_end, "");
          break;
        }

      if (members)
        g_array_free (members, TRUE);
      g_array_free (root_members, TRUE);

      if (result)
        {
          JsonNode   *check = json_parse_config (result, NULL);
          JsonObject *left  = check ? json_get_servers (check, NULL) : NULL;

          if (! check || ! left ||
              json_object_has_member (left, GIMP_AGENT_CONNECT_SERVER_NAME))
            g_clear_pointer (&result, g_free);

          if (check)
            json_node_unref (check);
        }

      if (result)
        {
          *changed = TRUE;
          result   = add_bom (result, bom);
        }
      else
        {
          g_propagate_error (error, json_edit_failed ());
        }
    }

  json_node_unref (root);

  return result;
}



/*  diff  */

gchar *
gimp_agent_text_diff (const gchar *old_text,
                      const gchar *new_text)
{
  gchar  **a;
  gchar  **b;
  gint     na, nb;
  gint     pre  = 0;
  gint     post = 0;
  gint     i;
  GString *out;

  a  = g_strsplit (old_text ? old_text : "", "\n", -1);
  b  = g_strsplit (new_text ? new_text : "", "\n", -1);
  na = g_strv_length (a);
  nb = g_strv_length (b);

  /* Drop the empty piece after a final newline. */
  if (na > 0 && ! *a[na - 1])
    na--;
  if (nb > 0 && ! *b[nb - 1])
    nb--;

  while (pre < na && pre < nb && strcmp (a[pre], b[pre]) == 0)
    pre++;

  while (post < na - pre && post < nb - pre &&
         strcmp (a[na - 1 - post], b[nb - 1 - post]) == 0)
    post++;

  out = g_string_new (NULL);

  if (pre < na - post || pre < nb - post)
    g_string_append_printf (out, "@@ line %d @@\n", pre + 1);

  for (i = pre; i < na - post; i++)
    g_string_append_printf (out, "-%s\n", a[i]);

  for (i = pre; i < nb - post; i++)
    g_string_append_printf (out, "+%s\n", b[i]);

  g_strfreev (a);
  g_strfreev (b);

  return g_string_free (out, FALSE);
}


/*  status  */

void
gimp_agent_client_status_free (GimpAgentClientStatus *status)
{
  if (! status)
    return;

  g_free (status->program);
  g_free (status->config);
  g_free (status->command);
  g_free (status->problem);

  g_slice_free (GimpAgentClientStatus, status);
}

static gboolean
client_is_toml (GimpAgentClient client)
{
  return (client == GIMP_AGENT_CLIENT_CODEX ||
          client == GIMP_AGENT_CLIENT_GROK_BUILD);
}

GimpAgentClientStatus *
gimp_agent_client_status (GimpAgentClient      client,
                          GimpAgentConnectEnv *env)
{
  GimpAgentClientStatus *status;
  gchar                 *contents = NULL;
  GError                *error    = NULL;
  gsize                  max;

  g_return_val_if_fail (client < GIMP_AGENT_N_CLIENTS, NULL);
  g_return_val_if_fail (env != NULL, NULL);

  status         = g_slice_new0 (GimpAgentClientStatus);
  status->client = client;

  if (clients[client].method == GIMP_AGENT_CONNECT_SNIPPET)
    {
      status->state = GIMP_AGENT_CLIENT_REMOTE_ONLY;
      return status;
    }

  status->program = find_program (env, clients[client].program);

  /* Antigravity is also started as "antigravity". */
  if (! status->program && client == GIMP_AGENT_CLIENT_ANTIGRAVITY)
    status->program = find_program (env, "antigravity");

  status->config = gimp_agent_client_config_path (client, env);

  if (! status->program && ! client_config_dir_exists (client, env))
    {
      status->state = GIMP_AGENT_CLIENT_NOT_FOUND;
      return status;
    }

  status->state = GIMP_AGENT_CLIENT_AVAILABLE;

  max = (client == GIMP_AGENT_CLIENT_CLAUDE_CODE) ? CLAUDE_JSON_MAX_BYTES :
                                                     CONFIG_MAX_BYTES;

  if (! read_config (status->config, max, &contents, &error))
    {
      if (error)
        {
          status->state   = GIMP_AGENT_CLIENT_UNREADABLE;
          status->problem = g_strdup (error->message);
          g_clear_error (&error);
        }

      return status;
    }

  if (client_is_toml (client))
    status->command = toml_get_command_full (contents, &status->disabled,
                                             &error);
  else
    status->command = json_get_command_full (contents, &status->disabled,
                                             &error);

  g_free (contents);

  if (error)
    {
      status->state   = GIMP_AGENT_CLIENT_UNREADABLE;
      status->problem = g_strdup_printf ("%s: %s", status->config,
                                         error->message);
      g_clear_error (&error);
    }
  else if (status->command)
    {
      status->foreign = ! gimp_agent_command_is_gaimp (status->command) &&
                        ! (env->shim &&
                           strcmp (status->command, env->shim) == 0);
      status->state   = (env->shim && ! status->disabled &&
                         strcmp (status->command, env->shim) == 0) ?
                        GIMP_AGENT_CLIENT_CONNECTED : GIMP_AGENT_CLIENT_OTHER;
    }

  return status;
}


/*  config files  */

void
gimp_agent_config_change_free (GimpAgentConfigChange *change)
{
  if (! change)
    return;

  g_free (change->path);
  g_free (change->old_text);
  g_free (change->new_text);

  g_slice_free (GimpAgentConfigChange, change);
}

GimpAgentConfigChange *
gimp_agent_config_change_plan (GimpAgentClient       client,
                               GimpAgentConnectEnv  *env,
                               gboolean              connect,
                               GError              **error)
{
  GimpAgentConfigChange *change;
  gchar                 *contents = NULL;
  GError                *my_error = NULL;
  const gchar           *text;

  g_return_val_if_fail (client < GIMP_AGENT_N_CLIENTS, NULL);
  g_return_val_if_fail (env != NULL, NULL);
  g_return_val_if_fail (error == NULL || *error == NULL, NULL);

  if (clients[client].method != GIMP_AGENT_CONNECT_FILE)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                   _("GAIMP does not edit the configuration of %s."),
                   clients[client].name);
      return NULL;
    }

  if (connect && ! env->shim)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                   _("The gaimp-mcp command was not found."));
      return NULL;
    }

  change       = g_slice_new0 (GimpAgentConfigChange);
  change->path = gimp_agent_client_config_path (client, env);

  if (! read_config (change->path, CONFIG_MAX_BYTES, &contents, &my_error) &&
      my_error)
    {
      g_propagate_error (error, my_error);
      gimp_agent_config_change_free (change);
      return NULL;
    }

  change->old_text = contents;
  text             = contents ? contents : "";

  if (client_is_toml (client))
    {
      if (connect)
        change->new_text = gimp_agent_toml_merge_full (
                             text, env->shim, env->gimp3_directory,
                             /* Grok Build's own default (6000 s) is
                              * longer than GAIMP's.
                              */
                             client == GIMP_AGENT_CLIENT_GROK_BUILD ?
                             GIMP_AGENT_MERGE_NO_TOOL_TIMEOUT : 0,
                             &change->changed, &my_error);
      else
        change->new_text = gimp_agent_toml_remove (text, &change->changed,
                                                   &my_error);
    }
  else
    {
      if (connect)
        change->new_text = gimp_agent_json_merge (text, env->shim,
                                                  env->gimp3_directory,
                                                  &change->changed,
                                                  &my_error);
      else
        change->new_text = gimp_agent_json_remove (text, &change->changed,
                                                   &my_error);
    }

  if (! change->new_text &&
      g_error_matches (my_error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED))
    {
      gchar *command = client_is_toml (client) ?
                       gimp_agent_toml_get_command (text, NULL) :
                       gimp_agent_json_get_command (text, NULL);

      g_set_error (error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                   _("This \"gaimp\" entry wasn't added by GAIMP (it runs "
                     "%s); remove it in %s yourself."),
                   command && *command ? command : _("no local command"),
                   clients[client].name);
      g_free (command);
      g_clear_error (&my_error);
      gimp_agent_config_change_free (change);
      return NULL;
    }

  if (! change->new_text)
    {
      g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
                   "%s: %s", change->path, my_error->message);
      g_clear_error (&my_error);
      gimp_agent_config_change_free (change);
      return NULL;
    }

  return change;
}

static void
sync_dir (const gchar *directory)
{
#if defined(G_OS_UNIX) && defined(O_DIRECTORY)
  gint fd = g_open (directory, O_RDONLY | O_DIRECTORY | CONNECT_CLOEXEC, 0);

  if (fd >= 0)
    {
      fsync (fd);
      g_close (fd, NULL);
    }
#endif
}

/* A new file renamed into place; anything at @path (also a symlink) is
 * replaced, never written through.  The new contents go to a fresh
 * temporary file in the same directory, which is synced and then
 * renamed over @path: if anything fails, @path is left untouched.
 */
static gboolean
write_atomic (const gchar  *path,
              const gchar  *contents,
              gint          mode,
              GError      **error)
{
#ifdef G_OS_UNIX
  gchar       *tmp    = NULL;
  gsize        length = strlen (contents);
  gsize        done   = 0;
  gint         fd     = -1;
  gint         err    = 0;
  gint         i;

  for (i = 0; i < 100 && fd < 0; i++)
    {
      g_free (tmp);
      tmp = g_strdup_printf ("%s.gaimp-tmp-%08x", path, g_random_int ());

      fd = g_open (tmp,
                   O_WRONLY | O_CREAT | O_EXCL |
                   CONNECT_NOFOLLOW | CONNECT_CLOEXEC,
                   mode & 0777);

      if (fd < 0 && errno != EEXIST)
        break;
    }

  if (fd < 0)
    {
      err = errno;
      goto fail;
    }

  /* The umask may have narrowed the mode; set it as asked. */
  if (fchmod (fd, mode & 0777) != 0)
    {
      err = errno;
      goto fail;
    }

  while (done < length)
    {
      gssize n = write (fd, contents + done, length - done);

      if (n < 0)
        {
          if (errno == EINTR)
            continue;

          err = errno;
          goto fail;
        }

      done += n;
    }

  if (fsync (fd) != 0)
    {
      err = errno;
      goto fail;
    }

  if (close (fd) != 0)
    {
      fd  = -1;
      err = errno;
      goto fail;
    }

  fd = -1;

  if (rename (tmp, path) != 0)
    {
      err = errno;
      goto fail;
    }

  g_free (tmp);

  return TRUE;

 fail:
  if (fd >= 0)
    close (fd);

  if (tmp)
    g_unlink (tmp);

  g_free (tmp);

  g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (err),
               _("Could not write '%s': %s"), path, g_strerror (err));

  return FALSE;
#else
  /* g_file_set_contents_full() writes a temporary file and replaces
   * @path by renaming it; @path is untouched on failure.
   */
  return g_file_set_contents_full (path, contents, -1,
                                   G_FILE_SET_CONTENTS_CONSISTENT,
                                   mode, error);
#endif
}

gboolean
gimp_agent_config_change_apply (GimpAgentConfigChange  *change,
                                gchar                 **backup,
                                GError                **error)
{
  gchar    *current = NULL;
  GError   *my_error = NULL;
  gchar    *dir;
  gint      mode = 0600;
  GStatBuf  st;
  gboolean  success;

  g_return_val_if_fail (change != NULL, FALSE);
  g_return_val_if_fail (error == NULL || *error == NULL, FALSE);

  if (backup)
    *backup = NULL;

  if (! change->changed)
    return TRUE;

  /* Refuse if the file changed since the change was planned. */
  if (! read_config (change->path, CONFIG_MAX_BYTES, &current, &my_error) &&
      my_error)
    {
      g_propagate_error (error, my_error);
      return FALSE;
    }

  if (g_strcmp0 (current, change->old_text) != 0)
    {
      g_free (current);
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_WOULD_MERGE,
                   _("'%s' was changed by another program.  Try again."),
                   change->path);
      return FALSE;
    }

  g_free (current);

  dir = g_path_get_dirname (change->path);

  if (g_mkdir_with_parents (dir, 0700) != 0)
    {
      gint err = errno;

      g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (err),
                   _("Could not create '%s': %s"), dir, g_strerror (err));
      g_free (dir);
      return FALSE;
    }

  if (change->old_text)
    {
      gchar *bak = g_strconcat (change->path,
                                GIMP_AGENT_CONNECT_BACKUP_SUFFIX, NULL);

      if (g_stat (change->path, &st) == 0)
        mode = st.st_mode & 0777;

      /* The copy may hold secrets of other servers: 0600.  An older
       * copy is kept as .bak.1.
       */
      if (! gimp_agent_backup_rotate (bak, error) ||
          ! write_atomic (bak, change->old_text, 0600, error))
        {
          g_free (bak);
          g_free (dir);
          return FALSE;
        }

      if (backup)
        *backup = bak;
      else
        g_free (bak);
    }

  success = write_atomic (change->path, change->new_text, mode, error);

  if (success)
    sync_dir (dir);

  g_free (dir);

  return success;
}


/*  client commands  */

static gchar **
strv_new (const gchar *first,
          ...)
{
  GPtrArray   *array = g_ptr_array_new ();
  const gchar *arg;
  va_list      args;

  va_start (args, first);

  for (arg = first; arg; arg = va_arg (args, const gchar *))
    g_ptr_array_add (array, g_strdup (arg));

  va_end (args);

  g_ptr_array_add (array, NULL);

  return (gchar **) g_ptr_array_free (array, FALSE);
}

gchar ***
gimp_agent_connect_commands (GimpAgentClientStatus *status,
                             GimpAgentConnectEnv   *env,
                             gboolean               connect)
{
  GPtrArray   *commands;
  const gchar *program;

  g_return_val_if_fail (status != NULL, NULL);
  g_return_val_if_fail (env != NULL, NULL);

  commands = g_ptr_array_new ();
  program  = status->program;

  if (status->client == GIMP_AGENT_CLIENT_CLAUDE_CODE && program)
    {
      gboolean has_entry = (status->command != NULL ||
                            status->state == GIMP_AGENT_CLIENT_UNREADABLE);

      if (connect && status->state == GIMP_AGENT_CLIENT_CONNECTED)
        {
          /* Nothing to do. */
        }
      else if (connect && env->shim)
        {
          /* Replacing someone else's gaimp entry: it is shown first. */
          if (status->state == GIMP_AGENT_CLIENT_OTHER)
            g_ptr_array_add (commands,
                             strv_new (program, "mcp", "remove",
                                       "--scope", "user",
                                       GIMP_AGENT_CONNECT_SERVER_NAME, NULL));

          if (env->gimp3_directory)
            {
              gchar *env_arg = g_strconcat ("GIMP3_DIRECTORY=",
                                            env->gimp3_directory, NULL);

              g_ptr_array_add (commands,
                               strv_new (program, "mcp", "add",
                                         "--scope", "user",
                                         GIMP_AGENT_CONNECT_SERVER_NAME,
                                         "--env", env_arg,
                                         "--", env->shim, NULL));
              g_free (env_arg);
            }
          else
            {
              g_ptr_array_add (commands,
                               strv_new (program, "mcp", "add",
                                         "--scope", "user",
                                         GIMP_AGENT_CONNECT_SERVER_NAME,
                                         "--", env->shim, NULL));
            }
        }
      else if (! connect && has_entry && ! status->foreign)
        {
          g_ptr_array_add (commands,
                           strv_new (program, "mcp", "remove",
                                     "--scope", "user",
                                     GIMP_AGENT_CONNECT_SERVER_NAME, NULL));
        }
    }

  g_ptr_array_add (commands, NULL);

  return (gchar ***) g_ptr_array_free (commands, FALSE);
}

void
gimp_agent_connect_commands_free (gchar ***commands)
{
  gint i;

  if (! commands)
    return;

  for (i = 0; commands[i]; i++)
    g_strfreev (commands[i]);

  g_free (commands);
}

gchar *
gimp_agent_connect_commands_display (gchar ***commands)
{
  GString *out = g_string_new (NULL);
  gint     i, j;

  for (i = 0; commands && commands[i]; i++)
    {
      for (j = 0; commands[i][j]; j++)
        {
          gchar *quoted = g_shell_quote (commands[i][j]);

          if (j > 0)
            g_string_append_c (out, ' ');

          /* Plain words read better unquoted. */
          if (strspn (commands[i][j],
                      "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
                      "0123456789-_./=:") == strlen (commands[i][j]) &&
              *commands[i][j])
            g_string_append (out, commands[i][j]);
          else
            g_string_append (out, quoted);

          g_free (quoted);
        }

      g_string_append_c (out, '\n');
    }

  return g_string_free (out, FALSE);
}


typedef struct
{
  gchar               ***commands;
  GimpAgentConnectEnv   *env;
  guint                  timeout;
  gint                   index;
  GSubprocess           *process;
  guint                  timeout_id;
  gboolean               timed_out;
  GString               *output;
  GCancellable          *wait;       /* stops waiting on the pipes */
  gulong                 cancel_id;
  GimpAgentGroup        *group;      /* the command and all it starts */
} RunData;

static void run_next (GTask *task);


/*  Process groups  */

struct _GimpAgentGroup
{
  gint         refs;
  GSubprocess *process;   /* the command GAIMP started */
  guint        kill_id;   /* pending SIGKILL after a stop */
#ifndef G_OS_WIN32
  pid_t        keeper;    /* the group's leader; 0 once reaped */
  gint         control;   /* write end of the keeper's pipe, or -1 */
#endif
};

#ifndef G_OS_WIN32
/* How the group is kept safe to signal
 *
 * A process group's ID is its leader's PID.  If the command itself led
 * the group, GLib would reap it as soon as it exited, and from then on
 * GAIMP could not be sure the ID still named the command's group: once
 * the group is empty, the number can be handed to a new process.  So
 * the command's children could only be signalled while the command was
 * still alive, and a child that outlived it (or ignored SIGTERM while
 * the command exited) could be left behind.
 *
 * Instead, GAIMP first starts a small "keeper" process that leads a new
 * group and does nothing but wait; the command is then started inside
 * that group.  GLib never watches the keeper; only GAIMP reaps it, and
 * only after it has sent SIGKILL to the whole group.  As long as the
 * keeper is alive or an unreaped zombie, its PID, and so the group ID,
 * cannot be reused, so signalling the group is always safe: whether the
 * command has exited or not, and however often Stop is clicked.
 *
 * The keeper is "/bin/sh" running a one-line script (KEEPER_SCRIPT),
 * not a bare fork() of GAIMP: a fork that never calls exec() would keep
 * a copy-on-write image of all of GAIMP's memory, and every page GAIMP
 * changes during the run (image tiles, say) would become a private copy
 * in the keeper.  The absolute path keeps PATH out of it, and it gets an
 * empty environment.
 *
 * It ignores SIGTERM, SIGINT, SIGHUP and SIGQUIT (set before exec() and
 * again by the script's trap), so a stop's SIGTERM reaches the command
 * and its children but leaves the group in place for the SIGKILL.  GLib
 * closes every file descriptor except stdin/stdout/stderr (all
 * /dev/null) and fd 3, the read end of a pipe whose write end only GAIMP
 * holds and never writes to.  The script blocks reading fd 3.  "read"
 * only returns at end of file, that is when GAIMP closes its end (on
 * unref) or exits or crashes; the script then sends SIGKILL to its own
 * group, so nothing GAIMP started outlives it.  A normal end of a run
 * does not wait for that: GAIMP sends SIGKILL to the group itself first
 * (see group_kill_now()).
 */
#define KEEPER_SCRIPT "trap '' TERM INT HUP QUIT; read _ <&3; kill -KILL 0"

/* Runs in the keeper's child between fork() and exec(): only
 * async-signal-safe calls.
 */
static void
keeper_child_setup (gpointer user_data)
{
  struct sigaction sa;

  sa.sa_handler = SIG_IGN;
  sa.sa_flags   = 0;
  sigemptyset (&sa.sa_mask);
  sigaction (SIGTERM, &sa, NULL);
  sigaction (SIGINT,  &sa, NULL);
  sigaction (SIGHUP,  &sa, NULL);
  sigaction (SIGQUIT, &sa, NULL);

  if (setpgid (0, 0) != 0)
    _exit (127);
}

static pid_t
keeper_spawn (gint    *control,
              GError **error)
{
  const gchar *argv[] = { "/bin/sh", "-c", KEEPER_SCRIPT, NULL };
  const gchar *envp[] = { NULL };
  gint         fds[2];
  gint         target = 3;
  GPid         pid    = 0;

  /* GLib 2.78 wants O_CLOEXEC here and logs a debug line for the old
   * FD_CLOEXEC; older GLib only takes FD_CLOEXEC.
   */
#if GLIB_CHECK_VERSION (2, 78, 0)
  if (! g_unix_open_pipe (fds, O_CLOEXEC, error))
#else
  if (! g_unix_open_pipe (fds, FD_CLOEXEC, error))
#endif
    return 0;

  /* GLib returns only once the exec() has succeeded, so by then the
   * child_setup has made the keeper the leader of its own group.
   */
  if (! g_spawn_async_with_pipes_and_fds (NULL, argv, envp,
                                          G_SPAWN_DO_NOT_REAP_CHILD |
                                          G_SPAWN_STDIN_FROM_DEV_NULL |
                                          G_SPAWN_STDOUT_TO_DEV_NULL |
                                          G_SPAWN_STDERR_TO_DEV_NULL,
                                          keeper_child_setup, NULL,
                                          -1, -1, -1,
                                          &fds[0], &target, 1,
                                          &pid, NULL, NULL, NULL,
                                          error))
    {
      close (fds[0]);
      close (fds[1]);
      return 0;
    }

  close (fds[0]);

  *control = fds[1];

  return pid;
}

/* Runs in the command's child: join the keeper's group.  If that fails
 * the command is not run at all, rather than run where Stop cannot
 * reach what it starts.
 */
static void
group_child_setup (gpointer user_data)
{
  if (setpgid (0, (pid_t) GPOINTER_TO_INT (user_data)) != 0)
    _exit (127);
}
#endif

static void
group_kill_now (GimpAgentGroup *group)
{
  if (group->kill_id)
    {
      guint id = group->kill_id;

      /* Removing the source drops its reference; callers hold one. */
      group->kill_id = 0;
      g_source_remove (id);
    }

#ifndef G_OS_WIN32
  if (group->keeper > 0)
    {
      kill (- group->keeper, SIGKILL);

      /* SIGKILL cannot be ignored; this returns at once. */
      while (waitpid (group->keeper, NULL, 0) < 0 && errno == EINTR);

      group->keeper = 0;
    }

  if (group->control >= 0)
    {
      close (group->control);
      group->control = -1;
    }
#endif

  /* Already part of the group on POSIX; this is all there is on
   * Windows.
   */
  if (group->process && g_subprocess_get_identifier (group->process))
    g_subprocess_force_exit (group->process);
}

static gboolean
group_kill_timeout (gpointer user_data)
{
  GimpAgentGroup *group = user_data;

  group->kill_id = 0;
  group_kill_now (group);

  return G_SOURCE_REMOVE;
}

GimpAgentGroup *
gimp_agent_group_ref (GimpAgentGroup *group)
{
  g_return_val_if_fail (group != NULL, NULL);

  group->refs++;

  return group;
}

void
gimp_agent_group_unref (GimpAgentGroup *group)
{
  g_return_if_fail (group != NULL);

  if (--group->refs > 0)
    return;

  /* Nobody is left to stop it, so end whatever is still there. */
  group->refs = 1;
  group_kill_now (group);

  g_clear_object (&group->process);
  g_slice_free (GimpAgentGroup, group);
}

void
gimp_agent_group_stop (GimpAgentGroup *group)
{
  g_return_if_fail (group != NULL);

  if (group->kill_id)
    {
      /* Stopped already: do not wait for the rest of the second. */
      group_kill_now (group);
      return;
    }

#ifndef G_OS_WIN32
  if (group->keeper > 0)
    {
      kill (- group->keeper, SIGTERM);

      group->kill_id = g_timeout_add_full (G_PRIORITY_DEFAULT, 1000,
                                           group_kill_timeout,
                                           gimp_agent_group_ref (group),
                                           (GDestroyNotify)
                                           gimp_agent_group_unref);
      return;
    }
#endif

  group_kill_now (group);
}

void
gimp_agent_group_terminate (GimpAgentGroup *group,
                            guint           timeout_ms)
{
  g_return_if_fail (group != NULL);

#ifndef G_OS_WIN32
  if (group->keeper > 0)
    {
      gint64 end = g_get_monotonic_time () + (gint64) timeout_ms * 1000;

      kill (- group->keeper, SIGTERM);

      /* GLib reaps the command in its worker thread, so this needs no
       * main loop.
       */
      while (group->process &&
             g_subprocess_get_identifier (group->process) &&
             g_get_monotonic_time () < end)
        g_usleep (G_USEC_PER_SEC / 50);
    }
#endif

  group_kill_now (group);
}

gboolean
gimp_agent_group_is_ended (GimpAgentGroup *group)
{
  g_return_val_if_fail (group != NULL, TRUE);

#ifndef G_OS_WIN32
  return group->keeper == 0;
#else
  return ! (group->process && g_subprocess_get_identifier (group->process));
#endif
}

gint
gimp_agent_group_get_id (GimpAgentGroup *group)
{
  g_return_val_if_fail (group != NULL, 0);

#ifndef G_OS_WIN32
  return group->keeper;
#else
  return 0;
#endif
}

static void
run_stop (RunData *data)
{
  if (data->group)
    gimp_agent_group_stop (data->group);
}

static void
run_task_cancelled (GCancellable *cancellable,
                    GCancellable *wait)
{
  g_cancellable_cancel (wait);
}

static void
run_data_end_wait (RunData *data)
{
  if (data->wait)
    {
      GCancellable *cancellable = NULL;

      if (data->cancel_id)
        {
          /* The task's cancellable, if any, outlives the task data. */
          cancellable = g_object_get_data (G_OBJECT (data->wait),
                                           "gimp-agent-task-cancellable");
          g_cancellable_disconnect (cancellable, data->cancel_id);
        }

      data->cancel_id = 0;
      g_clear_object (&data->wait);
    }
}

static void
run_data_free (RunData *data)
{
  if (data->timeout_id)
    g_source_remove (data->timeout_id);

  run_data_end_wait (data);
  g_clear_pointer (&data->group, gimp_agent_group_unref);
  g_clear_object (&data->process);
  gimp_agent_connect_commands_free (data->commands);
  gimp_agent_connect_env_free (data->env);
  g_string_free (data->output, TRUE);

  g_slice_free (RunData, data);
}

static GimpAgentConnectEnv *
env_copy (GimpAgentConnectEnv *env)
{
  GimpAgentConnectEnv *copy = g_slice_new0 (GimpAgentConnectEnv);

  copy->home              = g_strdup (env->home);
  copy->codex_home        = g_strdup (env->codex_home);
  copy->claude_config_dir = g_strdup (env->claude_config_dir);
  copy->path              = g_strdup (env->path);
  copy->shim              = g_strdup (env->shim);
  copy->gimp3_directory   = g_strdup (env->gimp3_directory);
  copy->fallback_path     = g_strdup (env->fallback_path);

  return copy;
}

static gboolean
run_timeout (gpointer user_data)
{
  GTask   *task = user_data;
  RunData *data = g_task_get_task_data (task);

  data->timeout_id = 0;
  data->timed_out  = TRUE;

  run_stop (data);

  /* Do not wait for pipes a stray grandchild may still hold. */
  if (data->wait)
    g_cancellable_cancel (data->wait);

  return G_SOURCE_REMOVE;
}

static gchar *
truncate_text (const gchar *text)
{
  gchar *valid;

  if (! text)
    return g_strdup ("");

  valid = g_utf8_make_valid (text, -1);

  if (g_utf8_strlen (valid, -1) > STDERR_MAX_CHARS)
    {
      gchar *end = g_utf8_offset_to_pointer (valid, STDERR_MAX_CHARS);

      *end = '\0';
      return g_strconcat (valid, "…", NULL);
    }

  return valid;
}

static void
run_communicated (GObject      *source,
                  GAsyncResult *result,
                  gpointer      user_data)
{
  GTask    *task     = user_data;
  RunData  *data     = g_task_get_task_data (task);
  gchar    *out_text = NULL;
  gchar    *err_text = NULL;
  GError   *error    = NULL;
  gchar    *shown;

  g_subprocess_communicate_utf8_finish (G_SUBPROCESS (source), result,
                                        &out_text, &err_text, &error);

  if (data->timeout_id)
    {
      g_source_remove (data->timeout_id);
      data->timeout_id = 0;
    }

  shown = gimp_agent_connect_commands_display ((gchar **[])
                                               { data->commands[data->index],
                                                 NULL });
  g_strchomp (shown);

  run_data_end_wait (data);

  if (data->timed_out)
    {
      g_clear_error (&error);
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                               _("\"%s\" did not finish within %u seconds "
                                 "and was stopped."),
                               shown, data->timeout);
    }
  else if (error)
    {
      /* Cancelled: do not leave the client running. */
      run_stop (data);
      g_task_return_error (task, error);
    }
  else if (! g_subprocess_get_if_exited (G_SUBPROCESS (source)) ||
           g_subprocess_get_exit_status (G_SUBPROCESS (source)) != 0)
    {
      gchar *err = truncate_text ((err_text && *err_text) ? err_text :
                                  out_text);

      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED,
                               _("\"%s\" failed:\n%s"), shown, g_strstrip (err));
      g_free (err);
    }
  else
    {
      gchar *out = truncate_text (out_text);

      g_string_append (data->output, g_strstrip (out));
      if (data->output->len)
        g_string_append_c (data->output, '\n');
      g_free (out);

      data->index++;
      /* Ends anything the command left running. */
      g_clear_pointer (&data->group, gimp_agent_group_unref);
      g_clear_object (&data->process);
      run_next (task);
    }

  g_free (shown);
  g_free (out_text);
  g_free (err_text);
  g_object_unref (task);
}

/* Set by GAIMP's launcher or relocation code for GAIMP itself; a
 * client CLI written in Python or linked against other libraries could
 * break with them.  These are always dropped.
 */
static const gchar *always_unset[] =
{
  "PYTHONPATH", "PYTHONHOME", "GI_TYPELIB_PATH", NULL
};

/* These are dropped only if they point into GAIMP's own install folder
 * (a relocatable bundle), so a user's own setting survives.
 */
static const gchar *bundle_vars[] =
{
  "LD_LIBRARY_PATH", "DYLD_LIBRARY_PATH", "DYLD_FALLBACK_LIBRARY_PATH",
  "DYLD_FRAMEWORK_PATH", "DYLD_INSERT_LIBRARIES", "GIO_MODULE_DIR",
  "GDK_PIXBUF_MODULE_FILE", "GTK_PATH", "GTK_IM_MODULE_FILE",
  "GTK_DATA_PREFIX", "GTK_EXE_PREFIX", "FONTCONFIG_PATH",
  "FONTCONFIG_FILE", "GS_LIB", "LIBTHAI_DICTDIR", "WMF_FONTDIR",
  "GIMP2_DIRECTORY", "GIMP3_PLUGINDIR", "GIMP3_DATADIR",
  "GIMP3_SYSCONFDIR", "GIMP3_LOCALEDIR", NULL
};

static gboolean
value_in_prefix (const gchar *value,
                 const gchar *prefix)
{
  gchar    **parts = g_strsplit (value, G_SEARCHPATH_SEPARATOR_S, -1);
  gsize      len   = strlen (prefix);
  gboolean   found = FALSE;
  gint       i;

  for (i = 0; parts[i] && ! found; i++)
    found = (strncmp (parts[i], prefix, len) == 0 &&
             (parts[i][len] == '\0' || G_IS_DIR_SEPARATOR (parts[i][len])));

  g_strfreev (parts);

  return found;
}

static void
run_clean_env (GSubprocessLauncher *launcher,
               GimpAgentConnectEnv *env)
{
  gchar *prefix = NULL;
  gint   i;

  for (i = 0; always_unset[i]; i++)
    g_subprocess_launcher_unsetenv (launcher, always_unset[i]);

  /* The shim is <prefix>/bin/gaimp-mcp or <prefix>/lib/gimp/.../... ;
   * two levels up is a good enough idea of GAIMP's own prefix.
   */
  if (env->shim && g_path_is_absolute (env->shim))
    {
      gchar *bin = g_path_get_dirname (env->shim);

      prefix = g_path_get_dirname (bin);
      g_free (bin);

      /* A system-wide install shares its prefix with everything else. */
      if (! strcmp (prefix, "/") || ! strcmp (prefix, "/usr") ||
          ! strcmp (prefix, "/usr/local") || ! strcmp (prefix, "."))
        g_clear_pointer (&prefix, g_free);
    }

  if (prefix)
    {
      for (i = 0; bundle_vars[i]; i++)
        {
          const gchar *value = g_getenv (bundle_vars[i]);

          if (value && value_in_prefix (value, prefix))
            g_subprocess_launcher_unsetenv (launcher, bundle_vars[i]);
        }
    }

  g_free (prefix);
}

GSubprocess *
gimp_agent_process_spawn (const gchar * const  *argv,
                          GimpAgentConnectEnv  *env,
                          GSubprocessFlags      flags,
                          const gchar          *cwd,
                          GimpAgentGroup      **group,
                          GError              **error)
{
  GSubprocessLauncher *launcher;
  GSubprocess         *process;
#ifndef G_OS_WIN32
  pid_t                keeper  = 0;
  gint                 control = -1;
#endif

  g_return_val_if_fail (argv != NULL && argv[0] != NULL, NULL);
  g_return_val_if_fail (env != NULL, NULL);
  g_return_val_if_fail (group != NULL && *group == NULL, NULL);

#ifndef G_OS_WIN32
  keeper = keeper_spawn (&control, error);
  if (! keeper)
    return NULL;
#endif

  launcher = g_subprocess_launcher_new (flags);

  run_clean_env (launcher, env);

  if (env->home)
    g_subprocess_launcher_setenv (launcher, "HOME", env->home, TRUE);
  if (env->path || env->fallback_path)
    {
      /* The program may have been found in a fallback folder, and may
       * need its neighbours (node next to an npm script, say).
       */
      gchar *path = g_strjoin (G_SEARCHPATH_SEPARATOR_S,
                               env->path ? env->path : "",
                               env->fallback_path ? env->fallback_path : "",
                               NULL);

      g_subprocess_launcher_setenv (launcher, "PATH", path, TRUE);
      g_free (path);
    }
  if (env->claude_config_dir)
    g_subprocess_launcher_setenv (launcher, "CLAUDE_CONFIG_DIR",
                                  env->claude_config_dir, TRUE);
  if (env->codex_home)
    g_subprocess_launcher_setenv (launcher, "CODEX_HOME",
                                  env->codex_home, TRUE);

  if (cwd)
    g_subprocess_launcher_set_cwd (launcher, cwd);

#ifndef G_OS_WIN32
  g_subprocess_launcher_set_child_setup (launcher, group_child_setup,
                                         GINT_TO_POINTER (keeper), NULL);
#endif

  process = g_subprocess_launcher_spawnv (launcher, argv, error);
  g_object_unref (launcher);

  *group = g_slice_new0 (GimpAgentGroup);
  (*group)->refs    = 1;
  (*group)->process = process ? g_object_ref (process) : NULL;
#ifndef G_OS_WIN32
  (*group)->keeper  = keeper;
  (*group)->control = control;
#endif

  if (! process)
    {
      /* Reaps the keeper again. */
      g_clear_pointer (group, gimp_agent_group_unref);
      return NULL;
    }

  return process;
}

static void
run_next (GTask *task)
{
  RunData *data  = g_task_get_task_data (task);
  GError  *error = NULL;

  if (! data->commands[data->index])
    {
      g_task_return_boolean (task, TRUE);
      return;
    }

  if (g_task_return_error_if_cancelled (task))
    return;

  /* stdin is /dev/null, so a client can never wait for an answer. */
  data->timed_out = FALSE;
  data->process   = gimp_agent_process_spawn ((const gchar * const *)
                                              data->commands[data->index],
                                              data->env,
                                              G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                              G_SUBPROCESS_FLAGS_STDERR_PIPE,
                                              NULL, &data->group, &error);

  if (! data->process)
    {
      g_task_return_error (task, error);
      return;
    }

  data->wait = g_cancellable_new ();
  if (g_task_get_cancellable (task))
    {
      GCancellable *cancellable = g_task_get_cancellable (task);

      g_object_set_data_full (G_OBJECT (data->wait),
                              "gimp-agent-task-cancellable",
                              g_object_ref (cancellable), g_object_unref);
      data->cancel_id = g_cancellable_connect (cancellable,
                                               G_CALLBACK (run_task_cancelled),
                                               data->wait, NULL);
    }

  data->timeout_id = g_timeout_add_seconds (data->timeout, run_timeout, task);

  g_subprocess_communicate_utf8_async (data->process, NULL, data->wait,
                                       run_communicated,
                                       g_object_ref (task));
}

void
gimp_agent_connect_run_async (gchar               ***commands,
                              GimpAgentConnectEnv   *env,
                              guint                  timeout_seconds,
                              GCancellable          *cancellable,
                              GAsyncReadyCallback    callback,
                              gpointer               user_data)
{
  GTask   *task;
  RunData *data;
  gint     n = 0;
  gint     i;

  g_return_if_fail (commands != NULL);
  g_return_if_fail (env != NULL);

  task = g_task_new (NULL, cancellable, callback, user_data);
  g_task_set_source_tag (task, gimp_agent_connect_run_async);

  data           = g_slice_new0 (RunData);
  data->env      = env_copy (env);
  data->timeout  = timeout_seconds > 0 ? timeout_seconds :
                                         GIMP_AGENT_CONNECT_TIMEOUT;
  data->output   = g_string_new (NULL);

  while (commands[n])
    n++;

  data->commands = g_new0 (gchar **, n + 1);
  for (i = 0; i < n; i++)
    data->commands[i] = g_strdupv (commands[i]);

  g_task_set_task_data (task, data, (GDestroyNotify) run_data_free);

  run_next (task);
  g_object_unref (task);
}

gboolean
gimp_agent_connect_run_finish (GAsyncResult  *result,
                               gchar        **output,
                               GError       **error)
{
  GTask   *task = G_TASK (result);
  RunData *data = g_task_get_task_data (task);

  g_return_val_if_fail (g_task_is_valid (result, NULL), FALSE);

  if (output)
    *output = g_strdup (data->output->str);

  return g_task_propagate_boolean (task, error);
}


/*  setup text  */

static gchar *
shim_or_placeholder (GimpAgentConnectEnv *env)
{
  return g_strdup (env->shim ? env->shim : "gaimp-mcp");
}

gchar *
gimp_agent_client_setup_text (GimpAgentClient      client,
                              GimpAgentConnectEnv *env,
                              const gchar         *bridge_url,
                              const gchar         *token_file)
{
  GString *out;
  gchar   *shim;
  gchar   *qshim;
  gchar   *config;
  gchar   *env_toml = NULL;
  gchar   *env_json = NULL;
  gchar   *env_arg  = NULL;

  g_return_val_if_fail (client < GIMP_AGENT_N_CLIENTS, NULL);
  g_return_val_if_fail (env != NULL, NULL);

  out    = g_string_new (NULL);
  shim   = shim_or_placeholder (env);
  qshim  = toml_quote (shim);    /* also valid JSON for these paths */
  config = gimp_agent_client_config_path (client, env);

  if (env->gimp3_directory)
    {
      gchar *q = toml_quote (env->gimp3_directory);

      env_toml = g_strdup_printf ("env = { GIMP3_DIRECTORY = %s }\n", q);
      env_json = g_strdup_printf (",\n      \"env\": { \"GIMP3_DIRECTORY\": %s }",
                                  q);
      env_arg  = g_shell_quote (env->gimp3_directory);
      g_free (q);
    }

  if (! token_file)
    token_file = "<GAIMP config folder>/gaimp-mcp/token";

  switch (client)
    {
    case GIMP_AGENT_CLIENT_CLAUDE_CODE:
      {
        gchar *q = g_shell_quote (shim);

        g_string_append (out, _("Run in a terminal:"));
        g_string_append (out, "\n\n");
        if (env_arg)
          g_string_append_printf (out,
                                  "  claude mcp add --scope user gaimp "
                                  "--env GIMP3_DIRECTORY=%s -- %s\n",
                                  env_arg, q);
        else
          g_string_append_printf (out,
                                  "  claude mcp add --scope user gaimp -- %s\n",
                                  q);
        g_string_append (out, "\n");
        g_string_append (out, _("Check it with:"));
        g_string_append (out, "\n\n  claude mcp list\n\n");
        g_string_append (out, _("To disconnect:"));
        g_string_append (out, "\n\n  claude mcp remove --scope user gaimp\n");
        g_free (q);
      }
      break;

    case GIMP_AGENT_CLIENT_CODEX:
    case GIMP_AGENT_CLIENT_GROK_BUILD:
      g_string_append_printf (out, _("Add this to %s:"), config);
      g_string_append (out, "\n\n");
      g_string_append_printf (out,
                              "[mcp_servers.gaimp]\n"
                              "command = %s\n"
                              "args = []\n"
                              "%s"
                              "startup_timeout_sec = %d\n",
                              qshim, env_toml ? env_toml : "",
                              GIMP_AGENT_CONNECT_STARTUP_SEC);
      /* Codex stops a tool call after 60 s by default, too short for a
       * large export; Grok Build's default is much longer, so leave it.
       */
      if (client == GIMP_AGENT_CLIENT_CODEX)
        g_string_append_printf (out, "tool_timeout_sec = %d\n",
                                GIMP_AGENT_CONNECT_STARTUP_SEC);
      g_string_append (out, "\n");
      g_string_append (out, _("Check it with:"));
      g_string_append_printf (out, "\n\n  %s mcp list\n\n",
                              clients[client].program);
      g_string_append (out, _("To disconnect, delete that table again."));
      g_string_append_c (out, '\n');
      break;

    case GIMP_AGENT_CLIENT_ANTIGRAVITY:
    case GIMP_AGENT_CLIENT_GEMINI_CLI:
      g_string_append_printf (out,
                              _("Add the \"gaimp\" entry to \"mcpServers\" "
                                "in %s:"),
                              config);
      g_string_append (out, "\n\n");
      g_string_append_printf (out,
                              "{\n"
                              "  \"mcpServers\": {\n"
                              "    \"gaimp\": {\n"
                              "      \"command\": %s,\n"
                              "      \"args\": []%s\n"
                              "    }\n"
                              "  }\n"
                              "}\n",
                              qshim, env_json ? env_json : "");
      g_string_append (out, "\n");
      g_string_append (out, _("Check it with:"));
      if (client == GIMP_AGENT_CLIENT_GEMINI_CLI)
        g_string_append (out, "\n\n  gemini mcp list\n\n");
      else
        {
          g_string_append (out, "\n\n  agy mcp list\n\n");
          g_string_append (out,
                           _("or, in Antigravity, open the agent panel's "
                             "\"…\" menu > MCP Servers > Manage MCP "
                             "Servers."));
          g_string_append (out, "\n\n");
        }
      g_string_append (out, _("To disconnect, delete that entry again."));
      g_string_append_c (out, '\n');
      break;

    case GIMP_AGENT_CLIENT_GROK_BOT:
      g_string_append (out,
                       _("Grok Bot runs in the cloud, not on this computer.  "
                         "It can only reach GAIMP through a public HTTPS "
                         "address, which lets anyone with the token edit "
                         "your images.  GAIMP never turns this on by "
                         "itself."));
      g_string_append (out, "\n\n");
      g_string_append (out,
                       _("1. Above, turn on \"Accept remote connections\" "
                         "and add your tunnel's host name to Allowed Host "
                         "Names.  Restart GAIMP."));
      g_string_append_c (out, '\n');
      g_string_append_printf (out,
                              _("2. Run an HTTPS tunnel to %s, for example "
                                "a Cloudflare or Tailscale Funnel tunnel."),
                              bridge_url ? bridge_url :
                              "http://127.0.0.1:39217/mcp");
      g_string_append_c (out, '\n');
      g_string_append (out,
                       _("3. In Grok: Connect apps > Add a custom connector "
                         "> Remote HTTPS, with:"));
      g_string_append (out, "\n\n");
      g_string_append (out, "  Server URL: https://<your-tunnel-host>/mcp\n");
      g_string_append (out, "  Header: Authorization: Bearer <token>\n\n");
      g_string_append_printf (out,
                              _("<token> is the contents of %s.  Turn remote "
                                "connections off again when you are done."),
                              token_file);
      g_string_append_c (out, '\n');
      break;

    case GIMP_AGENT_CLIENT_XAI_API:
      g_string_append (out,
                       _("The xAI API calls MCP servers from xAI's servers, "
                         "not from this computer.  It can only reach GAIMP "
                         "through a public HTTPS address, which lets anyone "
                         "with the token edit your images.  GAIMP never "
                         "turns this on by itself."));
      g_string_append (out, "\n\n");
      g_string_append (out,
                       _("Turn on \"Accept remote connections\", add your "
                         "tunnel's host name to Allowed Host Names, restart "
                         "GAIMP and run an HTTPS tunnel.  Then pass the "
                         "bridge as a remote MCP tool (Python, xai_sdk):"));
      g_string_append (out, "\n\n");
      g_string_append_printf (out,
                              "  import os, pathlib\n"
                              "  from xai_sdk.tools import mcp\n"
                              "  token = pathlib.Path(os.environ[\"GAIMP_TOKEN_FILE\"]).read_text().strip()\n"
                              "  tools = [mcp(server_url=\"https://<your-tunnel-host>/mcp\",\n"
                              "               server_label=\"gaimp\",\n"
                              "               extra_headers={\"Authorization\": \"Bearer \" + token})]\n\n");
      g_string_append_printf (out,
                              _("with GAIMP_TOKEN_FILE=%s.  The header is "
                                "set in full so that it is sent as "
                                "\"Bearer <token>\" exactly once.  Keep the "
                                "token out of your code and turn remote "
                                "connections off again when you are done."),
                              token_file);
      g_string_append_c (out, '\n');
      break;

    default:
      break;
    }

  g_free (shim);
  g_free (qshim);
  g_free (config);
  g_free (env_toml);
  g_free (env_json);
  g_free (env_arg);

  return g_string_free (out, FALSE);
}
