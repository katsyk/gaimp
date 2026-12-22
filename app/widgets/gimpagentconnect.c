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

#include <glib/gstdio.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>

#ifndef G_OS_WIN32
#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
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

  g_slice_free (GimpAgentConnectEnv, env);
}

/* g_find_program_in_path() with an explicit search path. */
static gchar *
find_program (const gchar *path,
              const gchar *program)
{
  gchar **dirs;
  gchar  *found = NULL;
  gint    i;

  if (! program || ! path)
    return NULL;

  dirs = g_strsplit (path, G_SEARCHPATH_SEPARATOR_S, -1);

  for (i = 0; dirs[i] && ! found; i++)
    {
      gchar *candidate;

      if (! *dirs[i] || ! g_path_is_absolute (dirs[i]))
        continue;

      candidate = g_build_filename (dirs[i], program, NULL);

      if (g_file_test (candidate, G_FILE_TEST_IS_EXECUTABLE) &&
          ! g_file_test (candidate, G_FILE_TEST_IS_DIR))
        found = candidate;
      else
        g_free (candidate);
    }

  g_strfreev (dirs);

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

gchar *
gimp_agent_toml_get_command (const gchar  *text,
                             GError      **error)
{
  TomlDoc     *doc;
  gint         header;
  gint         key;
  gboolean     dotted;
  gchar       *command = NULL;

  g_return_val_if_fail (text != NULL, NULL);

  doc = toml_doc_parse (text, error);
  if (! doc)
    return NULL;

  if (toml_locate (doc, &header, error) && header >= 0)
    {
      key = toml_find_key (doc, header, "command", &dotted);

      if (key >= 0 && doc->lines[key].value)
        {
          const gchar *p = doc->lines[key].value;

          command = toml_parse_string (&p);
          if (command && *skip_ws (p) != '\0')
            g_clear_pointer (&command, g_free);
        }

      /* An entry without a readable command is still an entry. */
      if (! command)
        command = g_strdup ("");
    }

  toml_doc_free (doc);

  return command;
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

gchar *
gimp_agent_toml_merge (const gchar  *text,
                       const gchar  *command,
                       const gchar  *gimp3_directory,
                       gboolean     *changed,
                       GError      **error)
{
  TomlDoc  *doc;
  gint      header;
  gchar    *result;
  gchar    *quoted;
  gchar    *env = NULL;

  g_return_val_if_fail (text != NULL, NULL);
  g_return_val_if_fail (command != NULL, NULL);
  g_return_val_if_fail (changed != NULL, NULL);

  *changed = FALSE;

  doc = toml_doc_parse (text, error);
  if (! doc)
    return NULL;

  if (! toml_locate (doc, &header, error))
    {
      toml_doc_free (doc);
      return NULL;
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
      g_ptr_array_add (doc->text,
                       g_strdup_printf ("tool_timeout_sec = %d",
                                        GIMP_AGENT_CONNECT_STARTUP_SEC));

      doc->final_newline = TRUE;
      *changed = TRUE;
    }
  else
    {
      struct
      {
        const gchar *name;
        gchar       *value;
        gboolean     only_if_missing;
      } keys[] =
      {
        { "command",             g_strdup (quoted),                  FALSE },
        { "args",                g_strdup ("[]"),                    FALSE },
        { "env",                 g_strdup (env),                     FALSE },
        { "startup_timeout_sec", g_strdup_printf ("%d",
                                   GIMP_AGENT_CONNECT_STARTUP_SEC),  TRUE  },
        { "tool_timeout_sec",    g_strdup_printf ("%d",
                                   GIMP_AGENT_CONNECT_STARTUP_SEC),  TRUE  },
      };
      const gchar *env_path[] = { "mcp_servers",
                                  GIMP_AGENT_CONNECT_SERVER_NAME,
                                  "env", NULL };
      GArray      *replace = g_array_new (FALSE, FALSE, sizeof (TomlEdit));
      GPtrArray   *append  = g_ptr_array_new ();
      gint         insert  = header + 1;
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

      /* An [mcp_servers.gaimp.env] table cannot take an env key too. */
      if (env)
        for (i = header + 1; i < doc->n_lines; i++)
          if (doc->lines[i].kind == TOML_HEADER &&
              path_equal (doc->lines[i].path, env_path))
            {
              g_propagate_error (error, toml_unsupported (i));
              failed = TRUE;
              break;
            }

      for (k = 0; k < G_N_ELEMENTS (keys) && ! failed; k++)
        {
          gboolean dotted;
          gint     line;

          if (! keys[k].value)
            continue;

          line = toml_find_key (doc, header, keys[k].name, &dotted);

          if (dotted)
            {
              /* e.g. env.GIMP3_DIRECTORY = "..." */
              g_propagate_error (error, toml_unsupported (header));
              failed = TRUE;
            }
          else if (line >= 0)
            {
              TomlEdit edit;

              if (keys[k].only_if_missing ||
                  g_strcmp0 (doc->lines[line].value, keys[k].value) == 0)
                continue;

              edit.start = line;
              edit.end   = doc->lines[line].end;
              edit.text  = g_strdup_printf ("%s = %s",
                                            keys[k].name, keys[k].value);
              g_array_append_val (replace, edit);
            }
          else
            {
              g_ptr_array_add (append,
                               g_strdup_printf ("%s = %s",
                                                keys[k].name, keys[k].value));
            }
        }

      for (k = 0; k < G_N_ELEMENTS (keys); k++)
        g_free (keys[k].value);

      if (! failed && (replace->len > 0 || append->len > 0))
        {
          /* The insertion point is below every replaced line, so insert
           * first; then replace bottom up.
           */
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

  return result;
}

static gboolean
toml_line_blank (TomlDoc *doc,
                 gint     i)
{
  return *skip_ws (g_ptr_array_index (doc->text, i)) == '\0';
}

gchar *
gimp_agent_toml_remove (const gchar  *text,
                        gboolean     *changed,
                        GError      **error)
{
  TomlDoc *doc;
  gint     header;
  gint     i;
  gchar   *result;
  gboolean *drop;

  g_return_val_if_fail (text != NULL, NULL);
  g_return_val_if_fail (changed != NULL, NULL);

  *changed = FALSE;

  doc = toml_doc_parse (text, error);
  if (! doc)
    return NULL;

  if (! toml_locate (doc, &header, error))
    {
      toml_doc_free (doc);
      return NULL;
    }

  if (header < 0)
    {
      result = g_strdup (text);
      toml_doc_free (doc);
      return result;
    }

  drop = g_new0 (gboolean, doc->n_lines);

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

  *changed = TRUE;
  result   = toml_doc_join (doc);
  toml_doc_free (doc);

  return result;
}


/*  JSON: mcpServers.gaimp  */

/* Antigravity's mcp_config.json and Gemini CLI's settings.json are
 * JSON.  The file is parsed, the one entry changed and the whole file
 * written back with two-space indentation, keeping the order of the
 * other keys.  Files with comments or other extensions are refused
 * (they could not be written back without losing something).
 */

static JsonNode *
json_parse_config (const gchar  *text,
                   GError      **error)
{
  JsonParser *parser;
  JsonNode   *root;
  GError     *strict = NULL;

  if (strspn (text, " \t\r\n") == strlen (text))
    return json_node_init_object (json_node_alloc (), json_object_new ());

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
                  gboolean   create,
                  GError   **error)
{
  JsonObject *object = json_node_get_object (root);
  JsonNode   *servers;

  servers = json_object_get_member (object, "mcpServers");

  if (! servers)
    {
      if (! create)
        return NULL;

      json_object_set_object_member (object, "mcpServers",
                                     json_object_new ());
      servers = json_object_get_member (object, "mcpServers");
    }

  if (! JSON_NODE_HOLDS_OBJECT (servers))
    {
      g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
                   _("\"mcpServers\" is not a JSON object."));
      return NULL;
    }

  return json_node_get_object (servers);
}

static gchar *
json_to_text (JsonNode *root)
{
  JsonGenerator *gen = json_generator_new ();
  gchar         *text;
  gchar         *result;

  json_generator_set_pretty (gen, TRUE);
  json_generator_set_indent (gen, 2);
  json_generator_set_root (gen, root);

  text   = json_generator_to_data (gen, NULL);
  result = g_strconcat (text, "\n", NULL);

  g_free (text);
  g_object_unref (gen);

  return result;
}

gchar *
gimp_agent_json_get_command (const gchar  *text,
                             GError      **error)
{
  JsonNode   *root;
  JsonObject *servers;
  JsonNode   *entry;
  gchar      *command = NULL;

  g_return_val_if_fail (text != NULL, NULL);

  root = json_parse_config (text, error);
  if (! root)
    return NULL;

  servers = json_get_servers (root, FALSE, error);
  entry   = servers ? json_object_get_member (servers,
                                              GIMP_AGENT_CONNECT_SERVER_NAME)
                    : NULL;

  if (entry)
    {
      if (JSON_NODE_HOLDS_OBJECT (entry))
        {
          JsonObject *obj = json_node_get_object (entry);
          JsonNode   *cmd = json_object_get_member (obj, "command");

          if (cmd && JSON_NODE_HOLDS_VALUE (cmd) &&
              json_node_get_value_type (cmd) == G_TYPE_STRING)
            command = g_strdup (json_node_get_string (cmd));
        }

      if (! command)
        command = g_strdup ("");
    }

  json_node_unref (root);

  return command;
}

gchar *
gimp_agent_json_merge (const gchar  *text,
                       const gchar  *command,
                       const gchar  *gimp3_directory,
                       gboolean     *changed,
                       GError      **error)
{
  JsonNode   *root;
  JsonObject *servers;
  JsonNode   *old_entry;
  JsonObject *entry;
  JsonNode   *new_entry;
  gchar      *result = NULL;

  g_return_val_if_fail (text != NULL, NULL);
  g_return_val_if_fail (command != NULL, NULL);
  g_return_val_if_fail (changed != NULL, NULL);

  *changed = FALSE;

  root = json_parse_config (text, error);
  if (! root)
    return NULL;

  servers = json_get_servers (root, TRUE, error);
  if (! servers)
    {
      json_node_unref (root);
      return NULL;
    }

  old_entry = json_object_get_member (servers,
                                      GIMP_AGENT_CONNECT_SERVER_NAME);
  entry     = json_object_new ();

  /* Keep the user's other settings of the entry (disabled, trust,
   * timeout, includeTools...); only the transport is GAIMP's.
   */
  if (old_entry && JSON_NODE_HOLDS_OBJECT (old_entry))
    {
      JsonObject *old = json_node_get_object (old_entry);
      GList      *members;
      GList      *list;

      members = json_object_get_members (old);

      for (list = members; list; list = list->next)
        {
          const gchar *name = list->data;

          json_object_set_member (entry, name,
                                  json_node_copy (json_object_get_member (old,
                                                                          name)));
        }

      g_list_free (members);
    }

  /* Exactly one transport: drop remote ones. */
  json_object_remove_member (entry, "url");
  json_object_remove_member (entry, "httpUrl");
  json_object_remove_member (entry, "serverUrl");
  json_object_remove_member (entry, "headers");
  json_object_remove_member (entry, "type");

  json_object_set_string_member (entry, "command", command);
  json_object_set_array_member (entry, "args", json_array_new ());

  if (gimp3_directory)
    {
      JsonNode   *env_node = json_object_get_member (entry, "env");
      JsonObject *env;

      if (env_node && JSON_NODE_HOLDS_OBJECT (env_node))
        {
          env = json_node_get_object (env_node);
        }
      else
        {
          json_object_set_object_member (entry, "env", json_object_new ());
          env = json_object_get_object_member (entry, "env");
        }

      json_object_set_string_member (env, "GIMP3_DIRECTORY", gimp3_directory);
    }

  new_entry = json_node_init_object (json_node_alloc (), entry);
  json_object_unref (entry);

  if (old_entry && json_node_equal (old_entry, new_entry))
    {
      json_node_unref (new_entry);
      result = g_strdup (text);
    }
  else
    {
      json_object_set_member (servers, GIMP_AGENT_CONNECT_SERVER_NAME,
                              new_entry);
      result   = json_to_text (root);
      *changed = TRUE;
    }

  json_node_unref (root);

  return result;
}

gchar *
gimp_agent_json_remove (const gchar  *text,
                        gboolean     *changed,
                        GError      **error)
{
  JsonNode   *root;
  JsonObject *servers;
  GError     *my_error = NULL;
  gchar      *result;

  g_return_val_if_fail (text != NULL, NULL);
  g_return_val_if_fail (changed != NULL, NULL);

  *changed = FALSE;

  root = json_parse_config (text, error);
  if (! root)
    return NULL;

  servers = json_get_servers (root, FALSE, &my_error);

  if (my_error)
    {
      g_propagate_error (error, my_error);
      json_node_unref (root);
      return NULL;
    }

  if (servers &&
      json_object_has_member (servers, GIMP_AGENT_CONNECT_SERVER_NAME))
    {
      json_object_remove_member (servers, GIMP_AGENT_CONNECT_SERVER_NAME);
      result   = json_to_text (root);
      *changed = TRUE;
    }
  else
    {
      result = g_strdup (text);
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

  status->program = find_program (env->path, clients[client].program);

  /* Antigravity is also started as "antigravity". */
  if (! status->program && client == GIMP_AGENT_CLIENT_ANTIGRAVITY)
    status->program = find_program (env->path, "antigravity");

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
    status->command = gimp_agent_toml_get_command (contents, &error);
  else
    status->command = gimp_agent_json_get_command (contents, &error);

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
      status->state = (env->shim && strcmp (status->command, env->shim) == 0) ?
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
        change->new_text = gimp_agent_toml_merge (text, env->shim,
                                                  env->gimp3_directory,
                                                  &change->changed,
                                                  &my_error);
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

      /* The copy may hold secrets of other servers: 0600. */
      if (! write_atomic (bak, change->old_text, 0600, error))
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
      else if (! connect && has_entry)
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
} RunData;

static void run_next (GTask *task);

static void
run_data_free (RunData *data)
{
  if (data->timeout_id)
    g_source_remove (data->timeout_id);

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

  return copy;
}

static gboolean
run_timeout (gpointer user_data)
{
  GTask   *task = user_data;
  RunData *data = g_task_get_task_data (task);

  data->timeout_id = 0;
  data->timed_out  = TRUE;

  if (data->process)
    g_subprocess_force_exit (data->process);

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

  if (error)
    {
      /* Cancelled: do not leave the client running. */
      g_subprocess_force_exit (G_SUBPROCESS (source));
      g_task_return_error (task, error);
    }
  else if (data->timed_out)
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                               _("\"%s\" did not finish within %u seconds "
                                 "and was stopped."),
                               shown, data->timeout);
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
      g_clear_object (&data->process);
      run_next (task);
    }

  g_free (shown);
  g_free (out_text);
  g_free (err_text);
  g_object_unref (task);
}

static void
run_next (GTask *task)
{
  RunData             *data = g_task_get_task_data (task);
  GSubprocessLauncher *launcher;
  GError              *error = NULL;

  if (! data->commands[data->index])
    {
      g_task_return_boolean (task, TRUE);
      return;
    }

  if (g_task_return_error_if_cancelled (task))
    return;

  /* stdin is /dev/null, so a client can never wait for an answer. */
  launcher = g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                        G_SUBPROCESS_FLAGS_STDERR_PIPE);

  if (data->env->home)
    g_subprocess_launcher_setenv (launcher, "HOME", data->env->home, TRUE);
  if (data->env->path)
    g_subprocess_launcher_setenv (launcher, "PATH", data->env->path, TRUE);
  if (data->env->claude_config_dir)
    g_subprocess_launcher_setenv (launcher, "CLAUDE_CONFIG_DIR",
                                  data->env->claude_config_dir, TRUE);
  if (data->env->codex_home)
    g_subprocess_launcher_setenv (launcher, "CODEX_HOME",
                                  data->env->codex_home, TRUE);

  data->timed_out = FALSE;
  data->process   = g_subprocess_launcher_spawnv (launcher,
                                                  (const gchar * const *)
                                                  data->commands[data->index],
                                                  &error);
  g_object_unref (launcher);

  if (! data->process)
    {
      g_task_return_error (task, error);
      return;
    }

  data->timeout_id = g_timeout_add_seconds (data->timeout, run_timeout, task);

  g_subprocess_communicate_utf8_async (data->process, NULL,
                                       g_task_get_cancellable (task),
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
                              "startup_timeout_sec = %d\n"
                              "tool_timeout_sec = %d\n",
                              qshim, env_toml ? env_toml : "",
                              GIMP_AGENT_CONNECT_STARTUP_SEC,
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
        g_string_append (out, "\n\n  agy mcp list\n\n");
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
                              "               authorization=\"Bearer \" + token)]\n\n");
      g_string_append_printf (out,
                              _("with GAIMP_TOKEN_FILE=%s.  GAIMP expects "
                                "\"Bearer <token>\"; if the Agent Activity dock "
                                "shows auth_failed, try the bare token.  Keep the token "
                                "out of your code and turn remote "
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
