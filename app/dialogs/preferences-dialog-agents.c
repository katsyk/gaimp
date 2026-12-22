/* GAIMP - AI-native image editor
 * Copyright (C) 2026 The GAIMP authors
 *
 * preferences-dialog-agents.c
 * The "AI Agents" page of the Preferences dialog: edits the settings.json
 * of the gaimp-mcp bridge (plug-ins/gaimp-mcp).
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

#include <gegl.h>
#include <gtk/gtk.h>
#include <json-glib/json-glib.h>

#include "libgimpbase/gimpbase.h"
#include "libgimpwidgets/gimpwidgets.h"

#include "dialogs-types.h"

#include "core/gimp.h"

#include "widgets/gimpagentbridge.h"
#include "widgets/gimpagentconnect.h"
#include "widgets/gimphelp-ids.h"
#include "widgets/gimpmessagebox.h"
#include "widgets/gimpmessagedialog.h"
#include "widgets/gimpprefsbox.h"
#include "widgets/gimpwidgets-constructors.h"

#include "preferences-dialog-agents.h"
#include "preferences-dialog-utils.h"

#include "gimp-intl.h"


/* The bridge reads settings.json once, when it starts (no hot-reload, so
 * an agent cannot raise its own permission level).  This page therefore
 * only writes the file; it never talks to a running bridge.
 */

#define PREFS_AGENTS_DATA_KEY "gimp-prefs-agents"

enum
{
  LIST_EXPORT_DIRS,
  LIST_OPEN_DIRS,
  LIST_ALLOWED_HOSTS,
  N_LISTS
};

enum
{
  COLUMN_VALUE,
  COLUMN_ICON,
  COLUMN_PROBLEM,
  N_COLUMNS
};

typedef struct _PrefsAgents       PrefsAgents;
typedef struct _PrefsAgentsList   PrefsAgentsList;
typedef struct _PrefsAgentsClient PrefsAgentsClient;

struct _PrefsAgentsClient
{
  PrefsAgents     *agents;
  GimpAgentClient  client;
  GtkWidget       *status_label;
  GtkWidget       *connect;
  GtkWidget       *disconnect;
};

struct _PrefsAgentsList
{
  PrefsAgents  *agents;
  gint          which;
  GtkListStore *store;
  GtkWidget    *view;
  GtkWidget    *entry;   /* host lists only */
  GtkWidget    *remove;
};

struct _PrefsAgents
{
  Gimp              *gimp;
  GtkWidget         *dialog;
  gchar             *gimp_dir;
  gchar             *bridge_dir;

  GimpAgentSettings *orig;
  GimpAgentSettings *edited;

  GtkWidget         *enabled_switch;
  GtkWidget         *permission_combo;
  GtkWidget         *full_hint;
  GtkWidget         *port_spin;
  GtkWidget         *remote_check;
  GtkWidget         *remote_hint;
  GtkWidget         *hosts_box;
  GtkWidget         *server_label;
  GtkWidget         *token_label;
  GtkWidget         *copy_label;

  PrefsAgentsList    lists[N_LISTS];

  GimpAgentConnectEnv *connect_env;
  GCancellable        *connect_cancellable; /* cancelled when freed     */
  PrefsAgentsClient    clients[GIMP_AGENT_N_CLIENTS];
  GtkWidget           *connect_label;
  gboolean             connect_busy;

  gboolean           updating;
  gboolean           shown;    /* the page was mapped at least once      */
  gboolean           touched;  /* the user changed or reset something    */
};


static void    prefs_agents_free            (PrefsAgents     *agents);
static gchar ** prefs_agents_list_target    (PrefsAgents     *agents,
                                             gint             which);
static void    prefs_agents_list_fill       (PrefsAgentsList *list);
static void    prefs_agents_list_sync       (PrefsAgentsList *list);
static void    prefs_agents_update_widgets  (PrefsAgents     *agents);
static void    prefs_agents_update_hints    (PrefsAgents     *agents);
static void    prefs_agents_update_server   (PrefsAgents     *agents);


/*  utilities  */

static PrefsAgents *
prefs_agents_get (GtkWidget *dialog)
{
  return g_object_get_data (G_OBJECT (dialog), PREFS_AGENTS_DATA_KEY);
}

static void
prefs_agents_free (PrefsAgents *agents)
{
  gint i;

  for (i = 0; i < N_LISTS; i++)
    g_clear_object (&agents->lists[i].store);

  /* A client command still running must not call back into us. */
  if (agents->connect_cancellable)
    {
      g_cancellable_cancel (agents->connect_cancellable);
      g_clear_object (&agents->connect_cancellable);
    }

  g_clear_pointer (&agents->connect_env, gimp_agent_connect_env_free);

  gimp_agent_settings_free (agents->orig);
  gimp_agent_settings_free (agents->edited);
  g_free (agents->gimp_dir);
  g_free (agents->bridge_dir);

  g_slice_free (PrefsAgents, agents);
}

static GtkWidget *
prefs_agents_label_new (const gchar *text,
                        gboolean     dim)
{
  GtkWidget *label = gtk_label_new (text);

  gtk_label_set_line_wrap (GTK_LABEL (label), TRUE);
  gtk_label_set_xalign (GTK_LABEL (label), 0.0);
  gtk_label_set_selectable (GTK_LABEL (label), TRUE);
  gtk_label_set_max_width_chars (GTK_LABEL (label), 60);

  if (dim)
    gimp_label_set_attributes (GTK_LABEL (label),
                               PANGO_ATTR_SCALE, PANGO_SCALE_SMALL,
                               -1);

  gtk_widget_set_visible (label, TRUE);

  return label;
}

static gchar **
prefs_agents_list_target (PrefsAgents *agents,
                          gint         which)
{
  switch (which)
    {
    case LIST_EXPORT_DIRS:   return agents->edited->export_dirs;
    case LIST_OPEN_DIRS:     return agents->edited->open_dirs;
    case LIST_ALLOWED_HOSTS: return agents->edited->allowed_hosts;
    }

  g_return_val_if_reached (NULL);
}

static void
prefs_agents_list_set_target (PrefsAgents  *agents,
                              gint          which,
                              gchar       **strv)
{
  gchar ***target = NULL;

  switch (which)
    {
    case LIST_EXPORT_DIRS:   target = &agents->edited->export_dirs;   break;
    case LIST_OPEN_DIRS:     target = &agents->edited->open_dirs;     break;
    case LIST_ALLOWED_HOSTS: target = &agents->edited->allowed_hosts; break;
    }

  g_return_if_fail (target != NULL);

  g_strfreev (*target);
  *target = strv;

  agents->touched = TRUE;
}


/*  folder and host lists  */

static void
prefs_agents_list_append (PrefsAgentsList *list,
                          const gchar     *value)
{
  const gchar *problem = NULL;
  GtkTreeIter  iter;

  if (list->which != LIST_ALLOWED_HOSTS)
    problem = gimp_agent_folder_problem (value, list->agents->gimp_dir);

  gtk_list_store_append (list->store, &iter);
  gtk_list_store_set (list->store, &iter,
                      COLUMN_VALUE,   value,
                      COLUMN_ICON,    problem ? GIMP_ICON_DIALOG_WARNING : NULL,
                      COLUMN_PROBLEM, problem,
                      -1);
}

static gboolean
prefs_agents_list_contains (PrefsAgentsList *list,
                            const gchar     *value)
{
  GtkTreeModel *model = GTK_TREE_MODEL (list->store);
  GtkTreeIter   iter;
  gboolean      valid;

  for (valid = gtk_tree_model_get_iter_first (model, &iter);
       valid;
       valid = gtk_tree_model_iter_next (model, &iter))
    {
      gchar    *str;
      gboolean  same;

      gtk_tree_model_get (model, &iter, COLUMN_VALUE, &str, -1);
      same = (g_strcmp0 (str, value) == 0);
      g_free (str);

      if (same)
        return TRUE;
    }

  return FALSE;
}

static void
prefs_agents_list_fill (PrefsAgentsList *list)
{
  gchar **strv = prefs_agents_list_target (list->agents, list->which);
  gint    i;

  gtk_list_store_clear (list->store);

  for (i = 0; strv && strv[i]; i++)
    prefs_agents_list_append (list, strv[i]);
}

static void
prefs_agents_list_sync (PrefsAgentsList *list)
{
  GtkTreeModel *model = GTK_TREE_MODEL (list->store);
  GPtrArray    *array = g_ptr_array_new ();
  GtkTreeIter   iter;
  gboolean      valid;

  for (valid = gtk_tree_model_get_iter_first (model, &iter);
       valid;
       valid = gtk_tree_model_iter_next (model, &iter))
    {
      gchar *str;

      gtk_tree_model_get (model, &iter, COLUMN_VALUE, &str, -1);
      g_ptr_array_add (array, str);
    }

  g_ptr_array_add (array, NULL);

  prefs_agents_list_set_target (list->agents, list->which,
                                (gchar **) g_ptr_array_free (array, FALSE));
}

static void
prefs_agents_list_add_value (PrefsAgentsList *list,
                             const gchar     *value)
{
  gchar *copy = g_strdup (value);

  /* Only typed host names are trimmed; a chosen folder is taken as it is
   * (a folder name may really start or end with a space).
   */
  if (list->which == LIST_ALLOWED_HOSTS)
    g_strstrip (copy);

  if (*copy && ! prefs_agents_list_contains (list, copy))
    {
      prefs_agents_list_append (list, copy);
      prefs_agents_list_sync (list);
    }

  g_free (copy);
}

static void
prefs_agents_list_add_clicked (GtkWidget       *button,
                               PrefsAgentsList *list)
{
  if (list->which == LIST_ALLOWED_HOSTS)
    {
      prefs_agents_list_add_value (list,
                                   gtk_entry_get_text (GTK_ENTRY (list->entry)));
      gtk_entry_set_text (GTK_ENTRY (list->entry), "");
    }
  else
    {
      GtkWidget *chooser;

      chooser = gtk_file_chooser_dialog_new (_("Select a Folder for AI Agents"),
                                             GTK_WINDOW (list->agents->dialog),
                                             GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
                                             _("_Cancel"), GTK_RESPONSE_CANCEL,
                                             _("_Select"), GTK_RESPONSE_ACCEPT,
                                             NULL);

      gtk_window_set_modal (GTK_WINDOW (chooser), TRUE);
      gtk_file_chooser_set_local_only (GTK_FILE_CHOOSER (chooser), TRUE);

      if (gtk_dialog_run (GTK_DIALOG (chooser)) == GTK_RESPONSE_ACCEPT)
        {
          gchar *path = gtk_file_chooser_get_filename (GTK_FILE_CHOOSER (chooser));

          if (path)
            {
              /* The file name encoding may not be UTF-8; settings.json
               * must be.
               */
              gchar *utf8 = g_filename_to_utf8 (path, -1, NULL, NULL, NULL);

              if (utf8)
                prefs_agents_list_add_value (list, utf8);
              else
                prefs_message (list->agents->dialog, GTK_MESSAGE_ERROR, FALSE,
                               _("The name of this folder cannot be stored "
                                 "in the AI agent settings, which must be "
                                 "UTF-8.  Please choose or rename another "
                                 "folder."));

              g_free (utf8);
            }

          g_free (path);
        }

      gtk_widget_destroy (chooser);
    }
}

static void
prefs_agents_list_remove_clicked (GtkWidget       *button,
                                  PrefsAgentsList *list)
{
  GtkTreeSelection *selection;
  GtkTreeIter       iter;

  selection = gtk_tree_view_get_selection (GTK_TREE_VIEW (list->view));

  if (gtk_tree_selection_get_selected (selection, NULL, &iter))
    {
      gtk_list_store_remove (list->store, &iter);
      prefs_agents_list_sync (list);
    }
}

static void
prefs_agents_list_selection_changed (GtkTreeSelection *selection,
                                     PrefsAgentsList  *list)
{
  gtk_widget_set_sensitive (list->remove,
                            gtk_tree_selection_get_selected (selection,
                                                             NULL, NULL));
}

static GtkWidget *
prefs_agents_list_new (PrefsAgents *agents,
                       gint         which,
                       const gchar *title,
                       const gchar *hint,
                       GtkWidget   *parent)
{
  PrefsAgentsList   *list = &agents->lists[which];
  GtkWidget         *vbox;
  GtkWidget         *scrolled;
  GtkWidget         *hbox;
  GtkWidget         *button;
  GtkTreeViewColumn *column;
  GtkCellRenderer   *cell;
  GtkTreeSelection  *selection;

  list->agents = agents;
  list->which  = which;
  list->store  = gtk_list_store_new (N_COLUMNS,
                                     G_TYPE_STRING,
                                     G_TYPE_STRING,
                                     G_TYPE_STRING);

  vbox = prefs_frame_new (title, GTK_CONTAINER (parent), FALSE);

  gtk_box_pack_start (GTK_BOX (vbox), prefs_agents_label_new (hint, TRUE),
                      FALSE, FALSE, 0);

  scrolled = gtk_scrolled_window_new (NULL, NULL);
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scrolled),
                                  GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_shadow_type (GTK_SCROLLED_WINDOW (scrolled),
                                       GTK_SHADOW_IN);
  gtk_widget_set_size_request (scrolled, -1, 80);
  gtk_box_pack_start (GTK_BOX (vbox), scrolled, FALSE, FALSE, 0);
  gtk_widget_set_visible (scrolled, TRUE);

  list->view = gtk_tree_view_new_with_model (GTK_TREE_MODEL (list->store));
  gtk_tree_view_set_headers_visible (GTK_TREE_VIEW (list->view), FALSE);
  gtk_tree_view_set_tooltip_column (GTK_TREE_VIEW (list->view),
                                    COLUMN_PROBLEM);
  gtk_container_add (GTK_CONTAINER (scrolled), list->view);
  gtk_widget_set_visible (list->view, TRUE);

  column = gtk_tree_view_column_new ();
  gtk_tree_view_append_column (GTK_TREE_VIEW (list->view), column);

  cell = gtk_cell_renderer_pixbuf_new ();
  gtk_tree_view_column_pack_start (column, cell, FALSE);
  gtk_tree_view_column_add_attribute (column, cell, "icon-name", COLUMN_ICON);

  cell = gtk_cell_renderer_text_new ();
  g_object_set (cell, "ellipsize", PANGO_ELLIPSIZE_MIDDLE, NULL);
  gtk_tree_view_column_pack_start (column, cell, TRUE);
  gtk_tree_view_column_add_attribute (column, cell, "text", COLUMN_VALUE);

  hbox = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_box_pack_start (GTK_BOX (vbox), hbox, FALSE, FALSE, 0);
  gtk_widget_set_visible (hbox, TRUE);

  if (which == LIST_ALLOWED_HOSTS)
    {
      list->entry = gtk_entry_new ();
      gtk_entry_set_placeholder_text (GTK_ENTRY (list->entry),
                                      _("Host name, e.g. tunnel.example.com"));
      gtk_box_pack_start (GTK_BOX (hbox), list->entry, TRUE, TRUE, 0);
      gtk_widget_set_visible (list->entry, TRUE);

      button = gtk_button_new_with_mnemonic (_("_Add"));
      g_signal_connect_swapped (list->entry, "activate",
                                G_CALLBACK (gtk_button_clicked), button);
    }
  else
    {
      button = gtk_button_new_with_mnemonic (_("_Add Folder…"));
    }

  gtk_box_pack_start (GTK_BOX (hbox), button, FALSE, FALSE, 0);
  gtk_widget_set_visible (button, TRUE);
  g_signal_connect (button, "clicked",
                    G_CALLBACK (prefs_agents_list_add_clicked), list);

  list->remove = gtk_button_new_with_mnemonic (_("_Remove"));
  gtk_box_pack_start (GTK_BOX (hbox), list->remove, FALSE, FALSE, 0);
  gtk_widget_set_visible (list->remove, TRUE);
  gtk_widget_set_sensitive (list->remove, FALSE);
  g_signal_connect (list->remove, "clicked",
                    G_CALLBACK (prefs_agents_list_remove_clicked), list);

  selection = gtk_tree_view_get_selection (GTK_TREE_VIEW (list->view));
  g_signal_connect (selection, "changed",
                    G_CALLBACK (prefs_agents_list_selection_changed), list);

  return gtk_widget_get_parent (vbox);
}


/*  the simple settings  */

static void
prefs_agents_enabled_notify (GtkSwitch   *widget,
                             GParamSpec  *pspec,
                             PrefsAgents *agents)
{
  if (agents->updating)
    return;

  agents->touched = TRUE;
  agents->edited->enabled = gtk_switch_get_active (widget);
}

static void
prefs_agents_permission_changed (GtkComboBox *combo,
                                 PrefsAgents *agents)
{
  GimpAgentPermission permission;

  if (agents->updating)
    return;

  agents->touched = TRUE;
  if (gimp_agent_permission_from_string (gtk_combo_box_get_active_id (combo),
                                         &permission))
    agents->edited->permission = permission;

  prefs_agents_update_hints (agents);
}

static void
prefs_agents_port_changed (GtkSpinButton *spin,
                           PrefsAgents   *agents)
{
  if (agents->updating)
    return;

  agents->touched = TRUE;
  agents->edited->port = gtk_spin_button_get_value_as_int (spin);
}

static void
prefs_agents_remote_toggled (GtkToggleButton *toggle,
                             PrefsAgents     *agents)
{
  if (agents->updating)
    return;

  agents->touched = TRUE;
  agents->edited->allow_remote = gtk_toggle_button_get_active (toggle);

  prefs_agents_update_hints (agents);
}

static void
prefs_agents_update_hints (PrefsAgents *agents)
{
  gtk_widget_set_visible (agents->full_hint,
                          agents->edited->permission ==
                          GIMP_AGENT_PERMISSION_FULL);
  gtk_widget_set_visible (agents->remote_hint, agents->edited->allow_remote);
  gtk_widget_set_sensitive (agents->hosts_box, agents->edited->allow_remote);
}

static void
prefs_agents_update_widgets (PrefsAgents *agents)
{
  gint i;

  agents->updating = TRUE;

  gtk_switch_set_active (GTK_SWITCH (agents->enabled_switch),
                         agents->edited->enabled);
  gtk_combo_box_set_active_id (GTK_COMBO_BOX (agents->permission_combo),
                               gimp_agent_permission_to_string (agents->edited->permission));
  gtk_spin_button_set_value (GTK_SPIN_BUTTON (agents->port_spin),
                             agents->edited->port);
  gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (agents->remote_check),
                                agents->edited->allow_remote);

  for (i = 0; i < N_LISTS; i++)
    prefs_agents_list_fill (&agents->lists[i]);

  agents->updating = FALSE;

  prefs_agents_update_hints (agents);
}


/*  connection and token  */

static gchar *
prefs_agents_token_file (PrefsAgents         *agents,
                         GimpAgentServerInfo *info)
{
  if (info && info->token_file)
    return g_strdup (info->token_file);

  return g_build_filename (agents->bridge_dir, GIMP_AGENT_TOKEN_FILENAME, NULL);
}

static void
prefs_agents_update_server (PrefsAgents *agents)
{
  GimpAgentServerInfo *info;
  gchar               *token_file;
  gchar               *text;

  info = gimp_agent_server_info_load (agents->bridge_dir);

  if (info && info->running && info->url)
    text = g_strdup_printf (_("The bridge is running at %s with the "
                              "permission level \"%s\"."),
                            info->url,
                            info->permission ? info->permission : "?");
  else
    text = g_strdup (_("The bridge is not running.  It starts with GAIMP "
                       "unless it is turned off here."));

  gtk_label_set_text (GTK_LABEL (agents->server_label), text);
  g_free (text);

  token_file = prefs_agents_token_file (agents, info);

  if (gimp_agent_token_regenerate_pending (agents->bridge_dir))
    text = g_strdup_printf (_("A new access token will be made the next time "
                              "GAIMP starts.  Until then the current token in "
                              "%s keeps working."),
                            token_file);
  else
    text = g_strdup_printf (_("Clients send the access token stored in %s.  "
                              "Clients that run the gaimp-mcp command read it "
                              "themselves."),
                            token_file);

  gtk_label_set_text (GTK_LABEL (agents->token_label), text);

  g_free (text);
  g_free (token_file);
  gimp_agent_server_info_free (info);
}

static void
prefs_agents_copy_clicked (GtkWidget   *button,
                           PrefsAgents *agents)
{
  GimpAgentServerInfo *info;
  GtkClipboard        *clipboard;
  GString             *string;
  gchar               *token_file;

  info       = gimp_agent_server_info_load (agents->bridge_dir);
  token_file = prefs_agents_token_file (agents, info);
  string     = g_string_new (NULL);

  /* Never the token itself: the clipboard is readable by other programs. */
  g_string_append (string, _("GAIMP MCP bridge"));
  g_string_append_c (string, '\n');

  if (info && info->running && info->url)
    {
      g_string_append_printf (string, _("URL: %s"), info->url);
    }
  else
    {
      gchar *url = g_strdup_printf ("http://127.0.0.1:%d/mcp",
                                    agents->orig->port);

      g_string_append_printf (string,
                              _("URL: %s (not running now; if the port is "
                                "taken, GAIMP uses a free one)"),
                              url);
      g_free (url);
    }

  g_string_append_c (string, '\n');
  g_string_append_printf (string,
                          _("Token: the contents of the file %s, sent as the "
                            "header \"Authorization: Bearer <token>\""),
                          token_file);
  g_string_append_c (string, '\n');
  g_string_append (string,
                   _("Clients that run the gaimp-mcp command find the URL "
                     "and the token themselves, for example:"));
  g_string_append (string, "\n  claude mcp add --scope user gaimp -- gaimp-mcp\n");

  clipboard = gtk_clipboard_get_for_display (gtk_widget_get_display (button),
                                             GDK_SELECTION_CLIPBOARD);
  gtk_clipboard_set_text (clipboard, string->str, -1);

  gtk_label_set_text (GTK_LABEL (agents->copy_label),
                      _("Copied.  The token itself is not copied."));
  gtk_widget_set_visible (agents->copy_label, TRUE);

  g_string_free (string, TRUE);
  g_free (token_file);
  gimp_agent_server_info_free (info);
}

static void
prefs_agents_regenerate_clicked (GtkWidget   *button,
                                 PrefsAgents *agents)
{
  GtkWidget *confirm;

  confirm = gimp_message_dialog_new (_("Regenerate Access Token"),
                                     GIMP_ICON_DIALOG_QUESTION,
                                     agents->dialog,
                                     GTK_DIALOG_MODAL |
                                     GTK_DIALOG_DESTROY_WITH_PARENT,
                                     gimp_standard_help_func, NULL,

                                     _("_Cancel"),     GTK_RESPONSE_CANCEL,
                                     _("_Regenerate"), GTK_RESPONSE_OK,

                                     NULL);

  gimp_dialog_set_alternative_button_order (GTK_DIALOG (confirm),
                                            GTK_RESPONSE_OK,
                                            GTK_RESPONSE_CANCEL,
                                            -1);

  gimp_message_box_set_primary_text (GIMP_MESSAGE_DIALOG (confirm)->box,
                                     _("Make a new access token for AI "
                                       "agents?"));
  gimp_message_box_set_text (GIMP_MESSAGE_DIALOG (confirm)->box,
                             _("The new token is made the next time GAIMP "
                               "starts; the current one keeps working until "
                               "then.  Clients you gave the old token to must "
                               "be given the new one.  Clients that run the "
                               "gaimp-mcp command pick it up themselves."));

  if (gimp_dialog_run (GIMP_DIALOG (confirm)) == GTK_RESPONSE_OK)
    {
      GError *error = NULL;

      if (! gimp_agent_request_token_regenerate (agents->bridge_dir, &error))
        {
          gchar *msg = g_strdup_printf (_("Could not request a new token: %s"),
                                        error->message);

          prefs_message (agents->dialog, GTK_MESSAGE_ERROR, FALSE, msg);

          g_free (msg);
          g_clear_error (&error);
        }

      prefs_agents_update_server (agents);
    }

  gtk_widget_destroy (confirm);
}

static void
prefs_agents_page_mapped (GtkWidget   *vbox,
                          PrefsAgents *agents)
{
  agents->shown = TRUE;
}

static void
prefs_agents_reset_clicked (GtkWidget   *button,
                            PrefsAgents *agents)
{
  prefs_agents_reset (agents->dialog);
}


/*  Connect an agent  */

typedef struct
{
  PrefsAgentsClient *row;
  GCancellable      *cancellable;
  gboolean           connect;
} PrefsAgentsRun;

static gchar *
prefs_agents_find_shim (void)
{
  GFile *file;
  gchar *path;

  file = gimp_installation_directory_file ("bin", "gaimp-mcp", NULL);
  path = file ? g_file_get_path (file) : NULL;
  g_clear_object (&file);

  if (path && g_file_test (path, G_FILE_TEST_IS_EXECUTABLE))
    return path;

  g_free (path);

  return g_find_program_in_path ("gaimp-mcp");
}

static gchar *
prefs_agents_bridge_url (PrefsAgents *agents)
{
  GimpAgentServerInfo *info;
  gchar               *url;

  info = gimp_agent_server_info_load (agents->bridge_dir);

  if (info && info->running && info->url)
    url = g_strdup (info->url);
  else
    url = g_strdup_printf ("http://127.0.0.1:%d/mcp", agents->orig->port);

  gimp_agent_server_info_free (info);

  return url;
}

static gchar *
prefs_agents_status_text (GimpAgentClientStatus *status)
{
  const gchar *program = gimp_agent_client_program_name (status->client);

  switch (status->state)
    {
    case GIMP_AGENT_CLIENT_NOT_FOUND:
      if (gimp_agent_client_method (status->client) == GIMP_AGENT_CONNECT_FILE &&
          status->config)
        return g_strdup_printf (_("Not found: neither the %s command nor %s "
                                  "exists."),
                                program, status->config);
      return g_strdup_printf (_("Not found: the %s command is not installed."),
                              program);

    case GIMP_AGENT_CLIENT_AVAILABLE:
      if (status->program)
        return g_strdup_printf (_("Not connected.  Found %s."),
                                status->program);
      if (status->config &&
          g_file_test (status->config, G_FILE_TEST_EXISTS))
        return g_strdup_printf (_("Not connected.  Found %s."),
                                status->config);
      return g_strdup_printf (_("Not connected.  Found its settings folder; "
                                "Connect creates %s."),
                              status->config ? status->config : "?");

    case GIMP_AGENT_CLIENT_CONNECTED:
      if (status->config)
        return g_strdup_printf (_("Connected: \"gaimp\" in %s runs this "
                                  "gaimp-mcp."),
                                status->config);
      return g_strdup (_("Connected: its \"gaimp\" server runs this "
                         "gaimp-mcp."));

    case GIMP_AGENT_CLIENT_OTHER:
      if (status->foreign)
        return g_strdup_printf (_("This \"gaimp\" entry wasn't added by "
                                  "GAIMP (it runs %s).  Connect replaces it "
                                  "with GAIMP's; to remove it, remove it in "
                                  "%s yourself."),
                                *status->command ? status->command :
                                                   _("no local command"),
                                gimp_agent_client_name (status->client));
      if (status->disabled)
        return g_strdup (_("Its \"gaimp\" server is switched off.  Connect "
                           "switches it on."));
      return g_strdup_printf (_("Its \"gaimp\" server runs another "
                                "gaimp-mcp: %s.  Connect points it at this "
                                "one."),
                              status->command ? status->command : "?");

    case GIMP_AGENT_CLIENT_UNREADABLE:
      return g_strdup_printf (_("GAIMP cannot edit this: %s  Use Show Setup "
                                "and set it up by hand."),
                              status->problem ? status->problem : "?");

    case GIMP_AGENT_CLIENT_REMOTE_ONLY:
      return g_strdup (_("Remote only: it needs remote connections and a "
                         "public HTTPS tunnel.  GAIMP never sets this up "
                         "for you; see Show Setup."));
    }

  return NULL;
}

static void
prefs_agents_update_client (PrefsAgentsClient *row)
{
  PrefsAgents           *agents = row->agents;
  GimpAgentClientStatus *status;
  gchar                 *text;
  gboolean               can_connect;
  gboolean               can_disconnect;

  status = gimp_agent_client_status (row->client, agents->connect_env);
  text   = prefs_agents_status_text (status);

  gtk_label_set_text (GTK_LABEL (row->status_label), text);

  can_connect    = (status->state == GIMP_AGENT_CLIENT_AVAILABLE ||
                    status->state == GIMP_AGENT_CLIENT_OTHER);
  /* Someone else's "gaimp" entry is never removed by GAIMP. */
  can_disconnect = (status->state == GIMP_AGENT_CLIENT_CONNECTED ||
                    (status->state == GIMP_AGENT_CLIENT_OTHER &&
                     ! status->foreign));

  if (! agents->connect_env->shim)
    can_connect = FALSE;

  if (row->connect)
    gtk_widget_set_sensitive (row->connect,
                              can_connect && ! agents->connect_busy);
  if (row->disconnect)
    gtk_widget_set_sensitive (row->disconnect,
                              can_disconnect && ! agents->connect_busy);

  g_free (text);
  gimp_agent_client_status_free (status);
}

static void
prefs_agents_update_clients (PrefsAgents *agents)
{
  gint i;

  for (i = 0; i < GIMP_AGENT_N_CLIENTS; i++)
    prefs_agents_update_client (&agents->clients[i]);
}

static void
prefs_agents_set_connect_label (PrefsAgents *agents,
                                const gchar *text)
{
  gtk_label_set_text (GTK_LABEL (agents->connect_label), text ? text : "");
  gtk_widget_set_visible (agents->connect_label, text != NULL);
}

static GtkWidget *
prefs_agents_text_view_new (const gchar *text)
{
  GtkWidget     *scrolled;
  GtkWidget     *view;
  GtkTextBuffer *buffer;

  buffer = gtk_text_buffer_new (NULL);
  gtk_text_buffer_set_text (buffer, text, -1);

  view = gtk_text_view_new_with_buffer (buffer);
  g_object_unref (buffer);

  gtk_text_view_set_editable (GTK_TEXT_VIEW (view), FALSE);
  gtk_text_view_set_monospace (GTK_TEXT_VIEW (view), TRUE);
  gtk_text_view_set_wrap_mode (GTK_TEXT_VIEW (view), GTK_WRAP_CHAR);
  gtk_text_view_set_left_margin (GTK_TEXT_VIEW (view), 6);
  gtk_text_view_set_right_margin (GTK_TEXT_VIEW (view), 6);
  gtk_widget_set_visible (view, TRUE);

  scrolled = gtk_scrolled_window_new (NULL, NULL);
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scrolled),
                                  GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_shadow_type (GTK_SCROLLED_WINDOW (scrolled),
                                       GTK_SHADOW_IN);
  gtk_widget_set_size_request (scrolled, 560, 220);
  gtk_container_add (GTK_CONTAINER (scrolled), view);
  gtk_widget_set_visible (scrolled, TRUE);

  return scrolled;
}

/* A modal dialog with a monospace text.  With @ok_label NULL it only
 * has Close and returns GTK_RESPONSE_CLOSE.
 */
static gint
prefs_agents_text_dialog (PrefsAgents *agents,
                          const gchar *title,
                          const gchar *icon_name,
                          const gchar *primary,
                          const gchar *secondary,
                          const gchar *text,
                          const gchar *ok_label)
{
  GtkWidget *dialog;
  gint       response;

  if (ok_label)
    {
      dialog = gimp_message_dialog_new (title, icon_name,
                                        agents->dialog,
                                        GTK_DIALOG_MODAL |
                                        GTK_DIALOG_DESTROY_WITH_PARENT,
                                        gimp_standard_help_func, NULL,

                                        _("_Cancel"), GTK_RESPONSE_CANCEL,
                                        ok_label,     GTK_RESPONSE_OK,

                                        NULL);

      gimp_dialog_set_alternative_button_order (GTK_DIALOG (dialog),
                                                GTK_RESPONSE_OK,
                                                GTK_RESPONSE_CANCEL,
                                                -1);
    }
  else
    {
      dialog = gimp_message_dialog_new (title, icon_name,
                                        agents->dialog,
                                        GTK_DIALOG_MODAL |
                                        GTK_DIALOG_DESTROY_WITH_PARENT,
                                        gimp_standard_help_func, NULL,

                                        _("_Close"), GTK_RESPONSE_CLOSE,

                                        NULL);
    }

  gimp_message_box_set_primary_text (GIMP_MESSAGE_DIALOG (dialog)->box,
                                     "%s", primary);
  if (secondary)
    gimp_message_box_set_text (GIMP_MESSAGE_DIALOG (dialog)->box,
                               "%s", secondary);

  if (text)
    gtk_box_pack_start (GTK_BOX (GIMP_MESSAGE_DIALOG (dialog)->box),
                        prefs_agents_text_view_new (text), TRUE, TRUE, 0);

  response = gimp_dialog_run (GIMP_DIALOG (dialog));
  gtk_widget_destroy (dialog);

  return response;
}

/* Says that changing @client's configuration failed, in a dialog
 * titled like the confirmation that came before it.
 */
static void
prefs_agents_error (PrefsAgents     *agents,
                    GimpAgentClient  client,
                    gboolean         connect,
                    const GError    *error)
{
  gchar *primary = g_strdup_printf (_("Could not change %s"),
                                    gimp_agent_client_name (client));

  prefs_agents_text_dialog (agents,
                            connect ?
                            _("Connect an Agent") :
                            _("Disconnect an Agent"),
                            GIMP_ICON_DIALOG_ERROR,
                            primary, error->message, NULL, NULL);
  g_free (primary);
}

static void
prefs_agents_setup_clicked (GtkWidget         *button,
                            PrefsAgentsClient *row)
{
  PrefsAgents         *agents = row->agents;
  GimpAgentServerInfo *info;
  gchar               *url;
  gchar               *token_file;
  gchar               *text;
  gchar               *primary;
  gchar               *secondary;

  info       = gimp_agent_server_info_load (agents->bridge_dir);
  token_file = prefs_agents_token_file (agents, info);
  url        = prefs_agents_bridge_url (agents);
  text       = gimp_agent_client_setup_text (row->client, agents->connect_env,
                                             url, token_file);

  primary   = g_strdup_printf (_("Connect %s to GAIMP"),
                               gimp_agent_client_name (row->client));
  /* The page is shipped in the GAIMP sources. */
  secondary = g_strdup_printf (_("More help: %s in the GAIMP sources.  "
                                 "The access token is never shown here, "
                                 "only the file it is stored in."),
                               gimp_agent_client_doc (row->client));

  prefs_agents_text_dialog (agents, _("Agent Setup"),
                            GIMP_ICON_DIALOG_INFORMATION,
                            primary, secondary, text, NULL);

  g_free (secondary);
  g_free (primary);
  g_free (text);
  g_free (url);
  g_free (token_file);
  gimp_agent_server_info_free (info);
}

static void
prefs_agents_run_done (GObject      *source,
                       GAsyncResult *result,
                       gpointer      user_data)
{
  PrefsAgentsRun    *run    = user_data;
  PrefsAgentsClient *row    = run->row;
  GError            *error  = NULL;
  gchar             *output = NULL;
  gboolean           success;

  success = gimp_agent_connect_run_finish (result, &output, &error);

  /* The Preferences dialog is gone: @row was freed with it. */
  if (g_cancellable_is_cancelled (run->cancellable))
    goto out;

  row->agents->connect_busy = FALSE;

  if (success)
    {
      gchar *msg;

      if (run->connect)
        msg = g_strdup_printf (_("%s is connected.  Check it with: %s mcp "
                                 "list"),
                               gimp_agent_client_name (row->client),
                               gimp_agent_client_program_name (row->client));
      else
        msg = g_strdup_printf (_("%s is disconnected."),
                               gimp_agent_client_name (row->client));

      prefs_agents_set_connect_label (row->agents, msg);
      g_free (msg);
    }
  else
    {
      prefs_agents_set_connect_label (row->agents,
                                      g_error_matches (error, G_IO_ERROR,
                                                       G_IO_ERROR_TIMED_OUT) ?
                                      _("Timed out.") : NULL);
      prefs_agents_error (row->agents, row->client, run->connect, error);
    }

  prefs_agents_update_clients (row->agents);

 out:
  g_clear_error (&error);
  g_free (output);
  g_object_unref (run->cancellable);
  g_slice_free (PrefsAgentsRun, run);
}

static void
prefs_agents_change_command (PrefsAgentsClient *row,
                             gboolean           connect)
{
  PrefsAgents           *agents = row->agents;
  GimpAgentClientStatus *status;
  gchar               ***commands;
  gchar                 *display;
  gchar                 *primary;
  PrefsAgentsRun        *run;

  status   = gimp_agent_client_status (row->client, agents->connect_env);
  commands = gimp_agent_connect_commands (status, agents->connect_env,
                                          connect);
  gimp_agent_client_status_free (status);

  if (! commands[0])
    {
      prefs_agents_set_connect_label (agents, _("Nothing to change."));
      gimp_agent_connect_commands_free (commands);
      prefs_agents_update_clients (agents);
      return;
    }

  display = gimp_agent_connect_commands_display (commands);
  primary = g_strdup_printf (connect ?
                             _("Connect %s to GAIMP?") :
                             _("Disconnect %s from GAIMP?"),
                             gimp_agent_client_name (row->client));

  if (prefs_agents_text_dialog (agents,
                                connect ?
                                _("Connect an Agent") :
                                _("Disconnect an Agent"),
                                GIMP_ICON_DIALOG_QUESTION,
                                primary,
                                _("GAIMP will run these commands, without a "
                                  "shell.  No access token is passed to "
                                  "them."),
                                display,
                                connect ?
                                _("C_onnect") : _("_Disconnect")) ==
      GTK_RESPONSE_OK)
    {
      run              = g_slice_new0 (PrefsAgentsRun);
      run->row         = row;
      run->connect     = connect;
      run->cancellable = g_object_ref (agents->connect_cancellable);

      agents->connect_busy = TRUE;
      prefs_agents_set_connect_label (agents, _("Running…"));
      prefs_agents_update_clients (agents);

      gimp_agent_connect_run_async (commands, agents->connect_env,
                                    GIMP_AGENT_CONNECT_TIMEOUT,
                                    agents->connect_cancellable,
                                    prefs_agents_run_done, run);
    }

  g_free (primary);
  g_free (display);
  gimp_agent_connect_commands_free (commands);
}

static void
prefs_agents_change_file (PrefsAgentsClient *row,
                          gboolean           connect)
{
  PrefsAgents           *agents = row->agents;
  GimpAgentConfigChange *change;
  GError                *error  = NULL;
  gchar                 *diff;
  gchar                 *primary;
  gchar                 *secondary;

  change = gimp_agent_config_change_plan (row->client, agents->connect_env,
                                          connect, &error);

  if (! change)
    {
      prefs_agents_error (agents, row->client, connect, error);
      g_clear_error (&error);
      prefs_agents_update_clients (agents);
      return;
    }

  if (! change->changed)
    {
      prefs_agents_set_connect_label (agents,
                                      connect ?
                                      _("Already connected; nothing to "
                                        "change.") :
                                      _("Not connected; nothing to "
                                        "change."));
      gimp_agent_config_change_free (change);
      prefs_agents_update_clients (agents);
      return;
    }

  diff    = gimp_agent_text_diff (change->old_text, change->new_text);
  primary = g_strdup_printf (connect ?
                             _("Connect %s to GAIMP?") :
                             _("Disconnect %s from GAIMP?"),
                             gimp_agent_client_name (row->client));

  if (change->old_text)
    secondary = g_strdup_printf (_("GAIMP will make these changes to %s and "
                                   "keep the old file as %s%s.  Other "
                                   "entries are kept.  No access token is "
                                   "written."),
                                 change->path, change->path,
                                 GIMP_AGENT_CONNECT_BACKUP_SUFFIX);
  else
    secondary = g_strdup_printf (_("GAIMP will create %s with this content.  "
                                   "No access token is written."),
                                 change->path);

  if (prefs_agents_text_dialog (agents,
                                connect ?
                                _("Connect an Agent") :
                                _("Disconnect an Agent"),
                                GIMP_ICON_DIALOG_QUESTION,
                                primary, secondary, diff,
                                connect ?
                                _("C_onnect") : _("_Disconnect")) ==
      GTK_RESPONSE_OK)
    {
      gchar *backup = NULL;

      if (gimp_agent_config_change_apply (change, &backup, &error))
        {
          GString *msg = g_string_new (NULL);

          if (connect)
            g_string_append_printf (msg,
                                    _("%s is connected.  Check it with: "
                                      "%s mcp list"),
                                    gimp_agent_client_name (row->client),
                                    gimp_agent_client_program_name (row->client));
          else
            g_string_append_printf (msg, _("%s is disconnected."),
                                    gimp_agent_client_name (row->client));

          if (backup)
            {
              g_string_append (msg, "  ");
              g_string_append_printf (msg, _("The old file is kept as %s."),
                                      backup);
            }

          prefs_agents_set_connect_label (agents, msg->str);
          g_string_free (msg, TRUE);
        }
      else
        {
          prefs_agents_error (agents, row->client, connect, error);
          g_clear_error (&error);
        }

      g_free (backup);
    }

  g_free (secondary);
  g_free (primary);
  g_free (diff);
  gimp_agent_config_change_free (change);

  prefs_agents_update_clients (agents);
}

static void
prefs_agents_connect_clicked (GtkWidget         *button,
                              PrefsAgentsClient *row)
{
  gboolean connect = (button == row->connect);

  if (row->agents->connect_busy)
    return;

  if (gimp_agent_client_method (row->client) == GIMP_AGENT_CONNECT_COMMAND)
    prefs_agents_change_command (row, connect);
  else
    prefs_agents_change_file (row, connect);
}

static void
prefs_agents_refresh_clicked (GtkWidget   *button,
                              PrefsAgents *agents)
{
  prefs_agents_set_connect_label (agents, NULL);
  prefs_agents_update_clients (agents);
}

static void
prefs_agents_connect_frame_new (PrefsAgents *agents,
                                GtkWidget   *vbox)
{
  GtkWidget *vbox2;
  GtkWidget *grid;
  GtkWidget *widget;
  GtkWidget *hbox;
  GtkWidget *button;
  gchar     *shim;
  gint       i;

  shim = prefs_agents_find_shim ();
  agents->connect_env         = gimp_agent_connect_env_new (shim);
  agents->connect_cancellable = g_cancellable_new ();
  g_free (shim);

  vbox2 = prefs_frame_new (_("Connect an Agent"), GTK_CONTAINER (vbox), FALSE);

  widget = prefs_hint_box_new (GIMP_ICON_DIALOG_INFORMATION,
                               _("Connect adds a \"gaimp\" server to the "
                                 "agent's own settings that runs the "
                                 "gaimp-mcp command, which finds the bridge "
                                 "and its access token itself.  GAIMP never "
                                 "writes the token into an agent's settings "
                                 "and shows every change before making "
                                 "it.  Changes are made right away, not when "
                                 "you press OK."));
  gtk_box_pack_start (GTK_BOX (vbox2), widget, FALSE, FALSE, 0);

  if (! agents->connect_env->shim)
    {
      widget = prefs_hint_box_new (GIMP_ICON_DIALOG_WARNING,
                                   _("The gaimp-mcp command was not found, "
                                     "so GAIMP cannot connect agents.  "
                                     "Show Setup still explains what to set "
                                     "up by hand."));
      gtk_box_pack_start (GTK_BOX (vbox2), widget, FALSE, FALSE, 0);
    }

  grid = gtk_grid_new ();
  gtk_grid_set_row_spacing (GTK_GRID (grid), 6);
  gtk_grid_set_column_spacing (GTK_GRID (grid), 6);
  gtk_box_pack_start (GTK_BOX (vbox2), grid, FALSE, FALSE, 0);
  gtk_widget_set_visible (grid, TRUE);

  for (i = 0; i < GIMP_AGENT_N_CLIENTS; i++)
    {
      PrefsAgentsClient *row = &agents->clients[i];
      GtkWidget         *labels;

      row->agents = agents;
      row->client = i;

      labels = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
      gtk_widget_set_hexpand (labels, TRUE);
      gtk_grid_attach (GTK_GRID (grid), labels, 0, i, 1, 1);
      gtk_widget_set_visible (labels, TRUE);

      widget = prefs_agents_label_new (gimp_agent_client_name (i), FALSE);
      gtk_label_set_selectable (GTK_LABEL (widget), FALSE);
      gimp_label_set_attributes (GTK_LABEL (widget),
                                 PANGO_ATTR_WEIGHT, PANGO_WEIGHT_BOLD,
                                 -1);
      gtk_box_pack_start (GTK_BOX (labels), widget, FALSE, FALSE, 0);

      row->status_label = prefs_agents_label_new (NULL, TRUE);
      gtk_label_set_max_width_chars (GTK_LABEL (row->status_label), 50);
      gtk_box_pack_start (GTK_BOX (labels), row->status_label,
                          FALSE, FALSE, 0);

      hbox = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);
      gtk_widget_set_valign (hbox, GTK_ALIGN_CENTER);
      gtk_grid_attach (GTK_GRID (grid), hbox, 1, i, 1, 1);
      gtk_widget_set_visible (hbox, TRUE);

      if (gimp_agent_client_method (i) != GIMP_AGENT_CONNECT_SNIPPET)
        {
          row->connect = gtk_button_new_with_mnemonic (_("Connect"));
          gtk_box_pack_start (GTK_BOX (hbox), row->connect, FALSE, FALSE, 0);
          gtk_widget_set_visible (row->connect, TRUE);
          g_signal_connect (row->connect, "clicked",
                            G_CALLBACK (prefs_agents_connect_clicked), row);

          row->disconnect = gtk_button_new_with_mnemonic (_("Disconnect"));
          gtk_box_pack_start (GTK_BOX (hbox), row->disconnect,
                              FALSE, FALSE, 0);
          gtk_widget_set_visible (row->disconnect, TRUE);
          g_signal_connect (row->disconnect, "clicked",
                            G_CALLBACK (prefs_agents_connect_clicked), row);
        }

      button = gtk_button_new_with_mnemonic (_("Show Setup…"));
      gtk_box_pack_end (GTK_BOX (hbox), button, FALSE, FALSE, 0);
      gtk_widget_set_visible (button, TRUE);
      g_signal_connect (button, "clicked",
                        G_CALLBACK (prefs_agents_setup_clicked), row);
    }

  hbox = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_box_pack_start (GTK_BOX (vbox2), hbox, FALSE, FALSE, 0);
  gtk_widget_set_visible (hbox, TRUE);

  button = gimp_icon_button_new (GIMP_ICON_VIEW_REFRESH, GTK_ICON_SIZE_BUTTON,
                                 _("Check _Again"));
  gtk_box_pack_start (GTK_BOX (hbox), button, FALSE, FALSE, 0);
  gtk_widget_set_visible (button, TRUE);
  g_signal_connect (button, "clicked",
                    G_CALLBACK (prefs_agents_refresh_clicked), agents);

  agents->connect_label = prefs_agents_label_new (NULL, TRUE);
  gtk_box_pack_start (GTK_BOX (vbox2), agents->connect_label, FALSE, FALSE, 0);
  gtk_widget_set_visible (agents->connect_label, FALSE);

  prefs_agents_update_clients (agents);
}


/*  public functions  */

void
prefs_agents_page_add (Gimp         *gimp,
                       GtkWidget    *dialog,
                       GimpPrefsBox *prefs_box)
{
  PrefsAgents *agents;
  GPtrArray   *warnings;
  GtkWidget   *vbox;
  GtkWidget   *vbox2;
  GtkWidget   *grid;
  GtkWidget   *hbox;
  GtkWidget   *button;
  GtkWidget   *widget;
  GtkTreeIter  iter;

  g_return_if_fail (GIMP_IS_GIMP (gimp));
  g_return_if_fail (GTK_IS_WIDGET (dialog));
  g_return_if_fail (GIMP_IS_PREFS_BOX (prefs_box));

  agents = g_slice_new0 (PrefsAgents);

  agents->gimp       = gimp;
  agents->dialog     = dialog;
  agents->gimp_dir   = g_strdup (gimp_directory ());
  agents->bridge_dir = g_build_filename (agents->gimp_dir,
                                         GIMP_AGENT_BRIDGE_DIRNAME, NULL);

  warnings       = g_ptr_array_new_with_free_func (g_free);
  agents->orig   = gimp_agent_settings_load (agents->bridge_dir, warnings);
  agents->edited = gimp_agent_settings_load (agents->bridge_dir, NULL);

  g_object_set_data_full (G_OBJECT (dialog), PREFS_AGENTS_DATA_KEY, agents,
                          (GDestroyNotify) prefs_agents_free);

  vbox = gimp_prefs_box_add_page (prefs_box,
                                  "gimp-prefs-folders-plug-ins",
                                  _("AI Agents"),
                                  _("AI Agents"),
                                  GIMP_HELP_PREFS_AGENTS,
                                  NULL,
                                  &iter);
  gimp_prefs_box_set_page_scrollable (prefs_box, vbox, TRUE);

  /* An invalid settings.json is only replaced once the user has seen
   * this page and its warning (see prefs_agents_apply()).
   */
  g_signal_connect (vbox, "map",
                    G_CALLBACK (prefs_agents_page_mapped), agents);

  button = gimp_prefs_box_set_page_resettable (prefs_box, vbox,
                                               _("Reset _AI Agents"));
  g_signal_connect (button, "clicked",
                    G_CALLBACK (prefs_agents_reset_clicked), agents);

  widget = prefs_hint_box_new (GIMP_ICON_DIALOG_INFORMATION,
                               _("AI agents such as Claude Code, Codex or "
                                 "Gemini CLI connect to GAIMP through the "
                                 "local MCP bridge.  These settings are read "
                                 "when GAIMP starts: changes take effect "
                                 "after restarting GAIMP."));
  gtk_box_pack_start (GTK_BOX (vbox), widget, FALSE, FALSE, 0);

  if (warnings->len > 0)
    {
      GString *string = g_string_new (_("Problems in the current settings "
                                        "file:"));
      guint    i;

      for (i = 0; i < warnings->len; i++)
        g_string_append_printf (string, "\n\xe2\x80\xa2 %s",
                                (const gchar *) g_ptr_array_index (warnings, i));

      widget = prefs_hint_box_new (GIMP_ICON_DIALOG_WARNING, string->str);
      gtk_box_pack_start (GTK_BOX (vbox), widget, FALSE, FALSE, 0);

      g_string_free (string, TRUE);
    }

  g_ptr_array_unref (warnings);

  /*  Bridge  */
  vbox2 = prefs_frame_new (_("Bridge"), GTK_CONTAINER (vbox), FALSE);

  grid = prefs_grid_new (GTK_CONTAINER (vbox2));

  agents->enabled_switch = gtk_switch_new ();
  gtk_widget_set_halign (agents->enabled_switch, GTK_ALIGN_START);
  prefs_widget_add_aligned (agents->enabled_switch,
                            _("_Let AI agents connect:"),
                            GTK_GRID (grid), 0, TRUE, NULL);
  g_signal_connect (agents->enabled_switch, "notify::active",
                    G_CALLBACK (prefs_agents_enabled_notify), agents);

  agents->permission_combo = gtk_combo_box_text_new ();
  gtk_combo_box_text_append (GTK_COMBO_BOX_TEXT (agents->permission_combo),
                             "read-only",
                             _("Read only: look at images, change nothing"));
  gtk_combo_box_text_append (GTK_COMBO_BOX_TEXT (agents->permission_combo),
                             "edit",
                             _("Edit: change open images, export to allowed "
                               "folders"));
  gtk_combo_box_text_append (GTK_COMBO_BOX_TEXT (agents->permission_combo),
                             "full",
                             _("Full: run any procedure and Python code"));
  prefs_widget_add_aligned (agents->permission_combo,
                            _("_Permission level:"),
                            GTK_GRID (grid), 1, FALSE, NULL);
  g_signal_connect (agents->permission_combo, "changed",
                    G_CALLBACK (prefs_agents_permission_changed), agents);

  agents->port_spin = gtk_spin_button_new_with_range (0, 65535, 1);
  gtk_spin_button_set_digits (GTK_SPIN_BUTTON (agents->port_spin), 0);
  gtk_widget_set_halign (agents->port_spin, GTK_ALIGN_START);
  prefs_widget_add_aligned (agents->port_spin,
                            _("P_ort:"),
                            GTK_GRID (grid), 2, TRUE, NULL);
  g_signal_connect (agents->port_spin, "value-changed",
                    G_CALLBACK (prefs_agents_port_changed), agents);

  gtk_box_pack_start (GTK_BOX (vbox2),
                      prefs_agents_label_new (_("If the port is taken, or is "
                                                "0, GAIMP uses a free port.  "
                                                "Clients that run the "
                                                "gaimp-mcp command find it "
                                                "themselves."),
                                              TRUE),
                      FALSE, FALSE, 0);

  agents->full_hint =
    prefs_hint_box_new (GIMP_ICON_DIALOG_WARNING,
                        _("Full permission lets any connected agent run "
                          "arbitrary Python code and procedures as you: it "
                          "can read, change or delete any of your files, "
                          "not only images.  Only use it with an agent you "
                          "trust, and switch back when you are done."));
  gtk_box_pack_start (GTK_BOX (vbox2), agents->full_hint, FALSE, FALSE, 0);
  gtk_widget_set_no_show_all (agents->full_hint, TRUE);

  /*  Folders  */
  prefs_agents_list_new (agents, LIST_EXPORT_DIRS,
                         _("Export Folders"),
                         _("At the Edit level, agents may save and export "
                           "files into these folders and their subfolders, "
                           "and open images from them, besides the folder an "
                           "image was opened from."),
                         vbox);
  prefs_agents_list_new (agents, LIST_OPEN_DIRS,
                         _("Open Folders"),
                         _("At the Edit level, agents may also open images "
                           "from these folders and their subfolders, but not "
                           "write to them."),
                         vbox);

  /*  Remote  */
  vbox2 = prefs_frame_new (_("Remote Connections"), GTK_CONTAINER (vbox), FALSE);

  agents->remote_check =
    gtk_check_button_new_with_mnemonic (_("Allow connections from _other "
                                          "computers"));
  gtk_box_pack_start (GTK_BOX (vbox2), agents->remote_check, FALSE, FALSE, 0);
  gtk_widget_set_visible (agents->remote_check, TRUE);
  g_signal_connect (agents->remote_check, "toggled",
                    G_CALLBACK (prefs_agents_remote_toggled), agents);

  gtk_box_pack_start (GTK_BOX (vbox2),
                      prefs_agents_label_new (_("Lets the bridge listen on a "
                                                "non-loopback address (the "
                                                "\"bind\" key of settings.json) "
                                                "and accept the host names "
                                                "below.  Off, the bridge only "
                                                "listens on this computer."),
                                              TRUE),
                      FALSE, FALSE, 0);

  agents->remote_hint =
    prefs_hint_box_new (GIMP_ICON_DIALOG_WARNING,
                        _("Danger: anyone on the network who learns the "
                          "access token can control GAIMP and, at the Full "
                          "level, your computer.  The connection is not "
                          "encrypted.  Only use this behind a tunnel you "
                          "control, never use the Full level with it, and "
                          "turn it off when you are done."));
  gtk_box_pack_start (GTK_BOX (vbox2), agents->remote_hint, FALSE, FALSE, 0);
  gtk_widget_set_no_show_all (agents->remote_hint, TRUE);

  agents->hosts_box =
    prefs_agents_list_new (agents, LIST_ALLOWED_HOSTS,
                           _("Allowed Host Names"),
                           _("Extra Host header values to accept with remote "
                             "connections, e.g. a tunnel's host name "
                             "(name, name:port or an IPv6 address).  The "
                             "loopback names are always accepted."),
                           vbox2);

  /*  Connection  */
  vbox2 = prefs_frame_new (_("Connection"), GTK_CONTAINER (vbox), FALSE);

  agents->server_label = prefs_agents_label_new (NULL, FALSE);
  gtk_box_pack_start (GTK_BOX (vbox2), agents->server_label, FALSE, FALSE, 0);

  agents->token_label = prefs_agents_label_new (NULL, TRUE);
  gtk_box_pack_start (GTK_BOX (vbox2), agents->token_label, FALSE, FALSE, 0);

  hbox = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_box_pack_start (GTK_BOX (vbox2), hbox, FALSE, FALSE, 0);
  gtk_widget_set_visible (hbox, TRUE);

  button = gimp_icon_button_new (GIMP_ICON_EDIT_COPY, GTK_ICON_SIZE_BUTTON,
                                 _("_Copy Connection Info"));
  gtk_widget_set_tooltip_text (button,
                               _("Copy the bridge URL and where to find the "
                                 "access token.  The token itself is not "
                                 "copied."));
  gtk_box_pack_start (GTK_BOX (hbox), button, FALSE, FALSE, 0);
  gtk_widget_set_visible (button, TRUE);
  g_signal_connect (button, "clicked",
                    G_CALLBACK (prefs_agents_copy_clicked), agents);

  button = gimp_icon_button_new (GIMP_ICON_VIEW_REFRESH, GTK_ICON_SIZE_BUTTON,
                                 _("Re_generate Token…"));
  gtk_box_pack_start (GTK_BOX (hbox), button, FALSE, FALSE, 0);
  gtk_widget_set_visible (button, TRUE);
  g_signal_connect (button, "clicked",
                    G_CALLBACK (prefs_agents_regenerate_clicked), agents);

  agents->copy_label = prefs_agents_label_new (NULL, TRUE);
  gtk_box_pack_start (GTK_BOX (vbox2), agents->copy_label, FALSE, FALSE, 0);
  gtk_widget_set_visible (agents->copy_label, FALSE);

  /*  Connect an Agent  */
  prefs_agents_connect_frame_new (agents, vbox);

  prefs_agents_update_widgets (agents);
  prefs_agents_update_server (agents);
}

gboolean
prefs_agents_apply (GtkWidget *dialog)
{
  PrefsAgents *agents;
  GError      *error = NULL;

  g_return_val_if_fail (GTK_IS_WIDGET (dialog), FALSE);

  agents = prefs_agents_get (dialog);

  if (! agents)
    return FALSE;

  /* Pressing OK without using this page leaves settings.json as it is,
   * even an invalid one: the user may be fixing it by hand.
   */
  if (! gimp_agent_settings_needs_save (agents->orig, agents->edited,
                                        agents->shown, agents->touched))
    return FALSE;

  /* Replacing a file the bridge refused: keep the user's version as
   * settings.json.bak first, and do not replace it if that fails.
   */
  if (agents->orig->invalid &&
      ! gimp_agent_settings_backup (agents->bridge_dir, &error))
    {
      gchar *msg = g_strdup_printf (_("The AI Agents settings were not "
                                      "saved: %s"),
                                    error->message);

      prefs_message (dialog, GTK_MESSAGE_ERROR, FALSE, msg);

      g_free (msg);
      g_clear_error (&error);

      return FALSE;
    }

  if (! gimp_agent_settings_save (agents->edited, agents->bridge_dir, &error))
    {
      gchar *msg = g_strdup_printf (_("Could not save the AI Agents "
                                      "settings: %s"),
                                    error->message);

      prefs_message (dialog, GTK_MESSAGE_ERROR, FALSE, msg);

      g_free (msg);
      g_clear_error (&error);

      return FALSE;
    }

  return TRUE;
}

void
prefs_agents_reset (GtkWidget *dialog)
{
  PrefsAgents       *agents;
  GimpAgentSettings *defaults;

  g_return_if_fail (GTK_IS_WIDGET (dialog));

  agents = prefs_agents_get (dialog);

  if (! agents)
    return;

  /* Reset what the page edits; keep the other keys of the file. */
  defaults = gimp_agent_settings_new_default ();

  agents->edited->enabled      = defaults->enabled;
  agents->edited->permission   = defaults->permission;
  agents->edited->port         = defaults->port;
  agents->edited->allow_remote = defaults->allow_remote;

  prefs_agents_list_set_target (agents, LIST_EXPORT_DIRS,
                                g_strdupv (defaults->export_dirs));
  prefs_agents_list_set_target (agents, LIST_OPEN_DIRS,
                                g_strdupv (defaults->open_dirs));
  prefs_agents_list_set_target (agents, LIST_ALLOWED_HOSTS,
                                g_strdupv (defaults->allowed_hosts));

  gimp_agent_settings_free (defaults);

  prefs_agents_update_widgets (agents);
}
