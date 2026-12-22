/* GAIMP - AI-native image editor
 * Copyright (C) 2026 The GAIMP authors
 *
 * gimpagentactivity.c
 * A dockable that shows what AI agents did through the gaimp-mcp bridge.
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

/* The bridge (plug-ins/gaimp-mcp) runs in its own process and appends one
 * JSON line per agent call to <gimpdir>/gaimp-mcp/activity.jsonl.  This
 * view follows that file: a GFileMonitor (plus a slow timer, for file
 * systems without change notification) asks for a poll, and every poll
 * runs in a GTask worker thread so file I/O never blocks the UI.  At most
 * one poll runs at a time; requests that come in meanwhile are folded
 * into one follow-up poll.
 */

#include "config.h"

#include <string.h>

#include <gegl.h>
#include <gtk/gtk.h>
#include <json-glib/json-glib.h>

#include "libgimpbase/gimpbase.h"
#include "libgimpwidgets/gimpwidgets.h"

#include "widgets-types.h"

#include "core/gimp.h"

#include "gimpagentactivity.h"
#include "gimpagentbridge.h"
#include "gimphelp-ids.h"

#include "gimp-intl.h"


/* Fallback poll while the view is shown, in case change notification
 * does not work for the configuration folder.
 */
#define FALLBACK_POLL_SECONDS 3


enum
{
  COLUMN_ICON,
  COLUMN_TIME,
  COLUMN_CLIENT,
  COLUMN_TOOL,
  COLUMN_ARGS,
  COLUMN_RESULT,
  COLUMN_UNDO,
  COLUMN_TOOLTIP,
  N_COLUMNS
};


struct _GimpAgentActivityPrivate
{
  Gimp               *gimp;
  gchar              *directory;

  GtkListStore       *store;
  GtkWidget          *view;
  GtkWidget          *status_label;
  GtkWidget          *clear_button;
  GtkWidget          *folder_button;

  GFileMonitor       *monitor;
  guint               timeout_id;

  /* Used only by the worker thread while a poll is running. */
  GimpAgentLogReader *reader;

  GCancellable       *cancellable;
  gboolean            polling;
  gboolean            poll_again;
};


typedef struct
{
  GPtrArray           *records;
  GimpAgentServerInfo *info;
  GimpAgentSettings   *settings;
  gboolean             token_pending;
  gboolean             more;
} PollResult;


static void       gimp_agent_activity_constructed  (GObject           *object);
static void       gimp_agent_activity_dispose      (GObject           *object);
static void       gimp_agent_activity_finalize     (GObject           *object);

static void       gimp_agent_activity_map          (GtkWidget         *widget);
static void       gimp_agent_activity_unmap        (GtkWidget         *widget);

static void       gimp_agent_activity_queue_poll   (GimpAgentActivity *activity);
static void       gimp_agent_activity_poll_thread  (GTask             *task,
                                                    gpointer           source,
                                                    gpointer           task_data,
                                                    GCancellable      *cancellable);
static void       gimp_agent_activity_poll_done    (GObject           *source,
                                                    GAsyncResult      *result,
                                                    gpointer           data);
static void       gimp_agent_activity_add_records  (GimpAgentActivity *activity,
                                                    GPtrArray         *records);
static void       gimp_agent_activity_set_status   (GimpAgentActivity *activity,
                                                    PollResult        *result);

static void       gimp_agent_activity_changed      (GFileMonitor      *monitor,
                                                    GFile             *file,
                                                    GFile             *other,
                                                    GFileMonitorEvent  event,
                                                    GimpAgentActivity *activity);
static gboolean   gimp_agent_activity_timeout      (gpointer           data);

static void       gimp_agent_activity_clear_clicked
                                                   (GtkWidget         *button,
                                                    GimpAgentActivity *activity);
static void       gimp_agent_activity_folder_clicked
                                                   (GtkWidget         *button,
                                                    GimpAgentActivity *activity);


G_DEFINE_TYPE_WITH_PRIVATE (GimpAgentActivity, gimp_agent_activity,
                            GIMP_TYPE_EDITOR)

#define parent_class gimp_agent_activity_parent_class


static void
poll_result_free (PollResult *result)
{
  if (result->records)
    g_ptr_array_unref (result->records);

  gimp_agent_server_info_free (result->info);
  gimp_agent_settings_free (result->settings);

  g_slice_free (PollResult, result);
}

static void
gimp_agent_activity_class_init (GimpAgentActivityClass *klass)
{
  GObjectClass   *object_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

  object_class->constructed = gimp_agent_activity_constructed;
  object_class->dispose     = gimp_agent_activity_dispose;
  object_class->finalize    = gimp_agent_activity_finalize;

  widget_class->map         = gimp_agent_activity_map;
  widget_class->unmap       = gimp_agent_activity_unmap;
}

static void
add_text_column (GtkTreeView *view,
                 const gchar *title,
                 gint         column,
                 gboolean     expand,
                 gint         max_width)
{
  GtkTreeViewColumn *tree_column;
  GtkCellRenderer   *cell;

  cell = gtk_cell_renderer_text_new ();
  g_object_set (cell,
                "ellipsize", PANGO_ELLIPSIZE_END,
                NULL);

  tree_column = gtk_tree_view_column_new_with_attributes (title, cell,
                                                          "text", column,
                                                          NULL);
  gtk_tree_view_column_set_resizable (tree_column, TRUE);
  gtk_tree_view_column_set_expand (tree_column, expand);
  gtk_tree_view_column_set_sizing (tree_column, GTK_TREE_VIEW_COLUMN_FIXED);
  gtk_tree_view_column_set_fixed_width (tree_column, max_width);

  gtk_tree_view_append_column (view, tree_column);
}

static void
gimp_agent_activity_init (GimpAgentActivity *activity)
{
  GimpAgentActivityPrivate *priv;
  GtkWidget                *scrolled_window;
  GtkTreeViewColumn        *column;
  GtkCellRenderer          *cell;

  activity->priv = priv = gimp_agent_activity_get_instance_private (activity);

  priv->status_label = gtk_label_new (NULL);
  gtk_label_set_xalign (GTK_LABEL (priv->status_label), 0.0);
  gtk_label_set_line_wrap (GTK_LABEL (priv->status_label), TRUE);
  gtk_widget_set_margin_start (priv->status_label, 4);
  gtk_widget_set_margin_end (priv->status_label, 4);
  gimp_label_set_attributes (GTK_LABEL (priv->status_label),
                             PANGO_ATTR_SCALE, PANGO_SCALE_SMALL,
                             -1);
  gtk_box_pack_start (GTK_BOX (activity), priv->status_label, FALSE, FALSE, 0);
  gtk_widget_set_visible (priv->status_label, TRUE);

  priv->store = gtk_list_store_new (N_COLUMNS,
                                    G_TYPE_STRING,  /* icon     */
                                    G_TYPE_STRING,  /* time     */
                                    G_TYPE_STRING,  /* client   */
                                    G_TYPE_STRING,  /* tool     */
                                    G_TYPE_STRING,  /* args     */
                                    G_TYPE_STRING,  /* result   */
                                    G_TYPE_STRING,  /* undo     */
                                    G_TYPE_STRING); /* tooltip  */

  scrolled_window = gtk_scrolled_window_new (NULL, NULL);
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scrolled_window),
                                  GTK_POLICY_AUTOMATIC,
                                  GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_shadow_type (GTK_SCROLLED_WINDOW (scrolled_window),
                                       GTK_SHADOW_IN);
  gtk_box_pack_start (GTK_BOX (activity), scrolled_window, TRUE, TRUE, 0);
  gtk_widget_set_visible (scrolled_window, TRUE);

  priv->view = gtk_tree_view_new_with_model (GTK_TREE_MODEL (priv->store));
  g_object_unref (priv->store);

  gtk_tree_view_set_fixed_height_mode (GTK_TREE_VIEW (priv->view), FALSE);
  gtk_tree_view_set_tooltip_column (GTK_TREE_VIEW (priv->view),
                                    COLUMN_TOOLTIP);
  gtk_tree_view_set_search_column (GTK_TREE_VIEW (priv->view), COLUMN_TOOL);

  cell   = gtk_cell_renderer_pixbuf_new ();
  column = gtk_tree_view_column_new_with_attributes (NULL, cell,
                                                     "icon-name", COLUMN_ICON,
                                                     NULL);
  gtk_tree_view_append_column (GTK_TREE_VIEW (priv->view), column);

  add_text_column (GTK_TREE_VIEW (priv->view), _("Time"),
                   COLUMN_TIME, FALSE, 70);
  add_text_column (GTK_TREE_VIEW (priv->view), _("Client"),
                   COLUMN_CLIENT, FALSE, 90);
  add_text_column (GTK_TREE_VIEW (priv->view), _("Tool"),
                   COLUMN_TOOL, FALSE, 110);
  add_text_column (GTK_TREE_VIEW (priv->view), _("Arguments"),
                   COLUMN_ARGS, TRUE, 140);
  add_text_column (GTK_TREE_VIEW (priv->view), _("Result"),
                   COLUMN_RESULT, TRUE, 140);
  add_text_column (GTK_TREE_VIEW (priv->view), _("Undo Step"),
                   COLUMN_UNDO, FALSE, 100);

  gtk_container_add (GTK_CONTAINER (scrolled_window), priv->view);
  gtk_widget_set_visible (priv->view, TRUE);

  priv->cancellable = g_cancellable_new ();
}

static void
gimp_agent_activity_constructed (GObject *object)
{
  GimpAgentActivity        *activity = GIMP_AGENT_ACTIVITY (object);
  GimpAgentActivityPrivate *priv     = activity->priv;
  gchar                    *path;
  GFile                    *dir;
  GError                   *error = NULL;

  G_OBJECT_CLASS (parent_class)->constructed (object);

  priv->clear_button =
    gimp_editor_add_button (GIMP_EDITOR (activity),
                            GIMP_ICON_EDIT_CLEAR,
                            _("Clear the view (the activity log on disk "
                              "is kept)"),
                            GIMP_HELP_AGENT_ACTIVITY_DIALOG,
                            G_CALLBACK (gimp_agent_activity_clear_clicked),
                            NULL,
                            G_OBJECT (activity));

  priv->folder_button =
    gimp_editor_add_button (GIMP_EDITOR (activity),
                            GIMP_ICON_DOCUMENT_OPEN,
                            _("Open the folder with the activity log"),
                            GIMP_HELP_AGENT_ACTIVITY_DIALOG,
                            G_CALLBACK (gimp_agent_activity_folder_clicked),
                            NULL,
                            G_OBJECT (activity));

  priv->directory = g_build_filename (gimp_directory (),
                                      GIMP_AGENT_BRIDGE_DIRNAME, NULL);

  path = g_build_filename (priv->directory, GIMP_AGENT_ACTIVITY_FILENAME,
                           NULL);
  priv->reader = gimp_agent_log_reader_new (path);
  g_free (path);

  dir = g_file_new_for_path (priv->directory);
  priv->monitor = g_file_monitor_directory (dir, G_FILE_MONITOR_WATCH_MOVES,
                                            NULL, &error);
  g_object_unref (dir);

  if (priv->monitor)
    {
      g_signal_connect (priv->monitor, "changed",
                        G_CALLBACK (gimp_agent_activity_changed),
                        activity);
    }
  else
    {
      /* The fallback timer still keeps the view current. */
      g_printerr ("Agent Activity: cannot watch %s: %s\n",
                  priv->directory, error->message);
      g_clear_error (&error);
    }

  gtk_label_set_text (GTK_LABEL (priv->status_label),
                      _("Reading the agent activity log…"));

  gimp_agent_activity_queue_poll (activity);
}

static void
gimp_agent_activity_dispose (GObject *object)
{
  GimpAgentActivity        *activity = GIMP_AGENT_ACTIVITY (object);
  GimpAgentActivityPrivate *priv     = activity->priv;

  g_cancellable_cancel (priv->cancellable);

  if (priv->monitor)
    {
      g_signal_handlers_disconnect_by_func (priv->monitor,
                                            gimp_agent_activity_changed,
                                            activity);
      g_file_monitor_cancel (priv->monitor);
      g_clear_object (&priv->monitor);
    }

  g_clear_handle_id (&priv->timeout_id, g_source_remove);

  G_OBJECT_CLASS (parent_class)->dispose (object);
}

static void
gimp_agent_activity_finalize (GObject *object)
{
  GimpAgentActivity        *activity = GIMP_AGENT_ACTIVITY (object);
  GimpAgentActivityPrivate *priv     = activity->priv;

  /* A running poll task holds a reference on us, so the worker thread
   * is done with the reader by now.
   */
  g_clear_pointer (&priv->reader, gimp_agent_log_reader_free);
  g_clear_object (&priv->cancellable);
  g_clear_pointer (&priv->directory, g_free);

  G_OBJECT_CLASS (parent_class)->finalize (object);
}

static void
gimp_agent_activity_map (GtkWidget *widget)
{
  GimpAgentActivity *activity = GIMP_AGENT_ACTIVITY (widget);

  GTK_WIDGET_CLASS (parent_class)->map (widget);

  if (! activity->priv->timeout_id)
    activity->priv->timeout_id =
      g_timeout_add_seconds (FALLBACK_POLL_SECONDS,
                             gimp_agent_activity_timeout, activity);

  gimp_agent_activity_queue_poll (activity);
}

static void
gimp_agent_activity_unmap (GtkWidget *widget)
{
  GimpAgentActivity *activity = GIMP_AGENT_ACTIVITY (widget);

  g_clear_handle_id (&activity->priv->timeout_id, g_source_remove);

  GTK_WIDGET_CLASS (parent_class)->unmap (widget);
}


/*  public functions  */

GtkWidget *
gimp_agent_activity_new (Gimp *gimp)
{
  GimpAgentActivity *activity;

  g_return_val_if_fail (GIMP_IS_GIMP (gimp), NULL);

  activity = g_object_new (GIMP_TYPE_AGENT_ACTIVITY, NULL);

  activity->priv->gimp = gimp;

  return GTK_WIDGET (activity);
}


/*  polling  */

static void
gimp_agent_activity_queue_poll (GimpAgentActivity *activity)
{
  GimpAgentActivityPrivate *priv = activity->priv;
  GTask                    *task;

  if (g_cancellable_is_cancelled (priv->cancellable))
    return;

  if (priv->polling)
    {
      priv->poll_again = TRUE;
      return;
    }

  priv->polling    = TRUE;
  priv->poll_again = FALSE;

  task = g_task_new (activity, priv->cancellable,
                     gimp_agent_activity_poll_done, NULL);
  g_task_set_task_data (task, priv->reader, NULL);
  g_task_run_in_thread (task, gimp_agent_activity_poll_thread);
  g_object_unref (task);
}

/* Runs in a worker thread: touch nothing but the reader and the files. */
static void
gimp_agent_activity_poll_thread (GTask        *task,
                                 gpointer      source,
                                 gpointer      task_data,
                                 GCancellable *cancellable)
{
  GimpAgentLogReader *reader = task_data;
  PollResult         *result;
  gchar              *directory;
  GError             *error  = NULL;

  if (g_task_return_error_if_cancelled (task))
    return;

  result = g_slice_new0 (PollResult);

  result->records = gimp_agent_log_reader_poll (reader, &result->more, &error);

  if (! result->records)
    {
      g_printerr ("Agent Activity: cannot read %s: %s\n",
                  gimp_agent_log_reader_get_path (reader), error->message);
      g_clear_error (&error);
    }

  directory = g_path_get_dirname (gimp_agent_log_reader_get_path (reader));

  result->info          = gimp_agent_server_info_load (directory);
  result->settings      = gimp_agent_settings_load (directory, NULL);
  result->token_pending = gimp_agent_token_regenerate_pending (directory);

  g_free (directory);

  g_task_return_pointer (task, result, (GDestroyNotify) poll_result_free);
}

static void
gimp_agent_activity_poll_done (GObject      *source,
                               GAsyncResult *async_result,
                               gpointer      data)
{
  GimpAgentActivity        *activity = GIMP_AGENT_ACTIVITY (source);
  GimpAgentActivityPrivate *priv     = activity->priv;
  PollResult               *result;

  priv->polling = FALSE;

  result = g_task_propagate_pointer (G_TASK (async_result), NULL);

  if (! result || g_cancellable_is_cancelled (priv->cancellable))
    {
      g_clear_pointer (&result, poll_result_free);
      return;
    }

  if (result->records)
    gimp_agent_activity_add_records (activity, result->records);

  gimp_agent_activity_set_status (activity, result);

  if (result->more || priv->poll_again)
    gimp_agent_activity_queue_poll (activity);

  poll_result_free (result);
}

static gchar *
record_tooltip (GimpAgentRecord *record)
{
  GString *str = g_string_new (record->ts);

  if (record->permission)
    g_string_append_printf (str, "\n%s %s", _("Permission:"),
                            record->permission);

  if (record->duration_ms >= 0.0)
    g_string_append_printf (str, "\n%s %.0f ms", _("Duration:"),
                            record->duration_ms);

  if (record->args)
    g_string_append_printf (str, "\n%s %s", _("Arguments:"), record->args);

  if (record->result)
    g_string_append_printf (str, "\n%s %s",
                            record->ok ? _("Result:") : _("Error:"),
                            record->result);

  /*  The Undo column is the last one and is easily cut off in a narrow
   *  dock, so the tooltip always names the undo step too.
   */
  if (record->undo_step)
    g_string_append_printf (str, "\n%s %s", _("Undo step:"),
                            record->undo_step);

  return g_markup_escape_text (str->str, -1);
}

static void
gimp_agent_activity_add_records (GimpAgentActivity *activity,
                                 GPtrArray         *records)
{
  GimpAgentActivityPrivate *priv  = activity->priv;
  GtkTreeModel             *model = GTK_TREE_MODEL (priv->store);
  GDateTime                *now;
  gchar                    *today;
  guint                     first = 0;
  guint                     i;
  gint                      n_rows;

  if (records->len == 0)
    return;

  /* Rows beyond the cap would be dropped again right away. */
  if (records->len > GIMP_AGENT_ACTIVITY_MAX_ROWS)
    first = records->len - GIMP_AGENT_ACTIVITY_MAX_ROWS;

  now   = g_date_time_new_now_local ();
  today = g_date_time_format (now, "%Y-%m-%d");
  g_date_time_unref (now);

  /* Newest on top. */
  for (i = first; i < records->len; i++)
    {
      GimpAgentRecord *record = g_ptr_array_index (records, i);
      const gchar     *icon;
      gchar           *time;
      gchar           *tooltip;

      if (record->is_event)
        icon = record->ok ? GIMP_ICON_DIALOG_INFORMATION :
                            GIMP_ICON_DIALOG_WARNING;
      else
        icon = record->ok ? NULL : GIMP_ICON_DIALOG_ERROR;

      time    = gimp_agent_record_time_label (record, today);
      tooltip = record_tooltip (record);

      gtk_list_store_insert_with_values (priv->store, NULL, 0,
                                         COLUMN_ICON,    icon,
                                         COLUMN_TIME,    time,
                                         COLUMN_CLIENT,  record->client,
                                         COLUMN_TOOL,    record->tool,
                                         COLUMN_ARGS,    record->args,
                                         COLUMN_RESULT,  record->result,
                                         COLUMN_UNDO,    record->undo_step,
                                         COLUMN_TOOLTIP, tooltip,
                                         -1);
      g_free (time);
      g_free (tooltip);
    }

  g_free (today);

  n_rows = gtk_tree_model_iter_n_children (model, NULL);

  while (n_rows > GIMP_AGENT_ACTIVITY_MAX_ROWS)
    {
      GtkTreeIter iter;

      if (! gtk_tree_model_iter_nth_child (model, &iter, NULL, n_rows - 1))
        break;

      gtk_list_store_remove (priv->store, &iter);
      n_rows--;
    }
}

static void
gimp_agent_activity_set_status (GimpAgentActivity *activity,
                                PollResult        *result)
{
  GimpAgentServerInfo *info     = result->info;
  GimpAgentSettings   *settings = result->settings;
  GString             *status   = g_string_new (NULL);

  if (info && info->running)
    {
      g_string_append_printf (status,
                              _("Bridge on · port %d · permission: %s"),
                              info->port,
                              info->permission ? info->permission : "?");

      if (info->remote)
        g_string_append_printf (status, " · %s",
                                _("remote connections allowed"));

      /* The port can differ anyway (a busy port makes the bridge pick
       * a free one), so only compare what the bridge always honours.
       */
      if (settings &&
          (! settings->enabled ||
           g_strcmp0 (gimp_agent_permission_to_string (settings->permission),
                      info->permission) != 0))
        {
          g_string_append_c (status, '\n');
          g_string_append (status,
                           _("Changed settings take effect after "
                             "restarting GAIMP."));
        }
    }
  else if (settings && settings->invalid)
    {
      /* Fail closed: the bridge refuses the whole file, whatever its
       * "enabled" says, so do not blame the Preferences switch.
       */
      g_string_append (status,
                       _("Bridge off: settings.json is not valid; the bridge "
                         "stays off until it is fixed."));
    }
  else if (settings && ! settings->enabled)
    {
      g_string_append (status,
                       _("Bridge off: turned off in Preferences → AI Agents."));
    }
  else
    {
      g_string_append (status,
                       _("Bridge off: not running.  It starts with GAIMP "
                         "unless it is turned off."));
    }

  if (result->token_pending)
    {
      g_string_append_c (status, '\n');
      g_string_append (status,
                       _("A new access token will be made when GAIMP "
                         "restarts."));
    }

  gtk_label_set_text (GTK_LABEL (activity->priv->status_label), status->str);

  g_string_free (status, TRUE);
}

static void
gimp_agent_activity_changed (GFileMonitor      *monitor,
                             GFile             *file,
                             GFile             *other,
                             GFileMonitorEvent  event,
                             GimpAgentActivity *activity)
{
  switch (event)
    {
    case G_FILE_MONITOR_EVENT_CHANGED:
    case G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT:
    case G_FILE_MONITOR_EVENT_CREATED:
    case G_FILE_MONITOR_EVENT_DELETED:
    case G_FILE_MONITOR_EVENT_RENAMED:
    case G_FILE_MONITOR_EVENT_MOVED_IN:
    case G_FILE_MONITOR_EVENT_MOVED_OUT:
      gimp_agent_activity_queue_poll (activity);
      break;

    default:
      break;
    }
}

static gboolean
gimp_agent_activity_timeout (gpointer data)
{
  gimp_agent_activity_queue_poll (GIMP_AGENT_ACTIVITY (data));

  return G_SOURCE_CONTINUE;
}


/*  buttons  */

static void
gimp_agent_activity_clear_clicked (GtkWidget         *button,
                                   GimpAgentActivity *activity)
{
  /* Only the view: the reader keeps its place, so the cleared rows do not
   * come back, and activity.jsonl is left alone.
   */
  gtk_list_store_clear (activity->priv->store);
}

static void
gimp_agent_activity_folder_clicked (GtkWidget         *button,
                                    GimpAgentActivity *activity)
{
  GimpAgentActivityPrivate *priv  = activity->priv;
  GError                   *error = NULL;
  gchar                    *path;
  GFile                    *file;
  gboolean                  success;

  path = g_build_filename (priv->directory, GIMP_AGENT_ACTIVITY_FILENAME,
                           NULL);

  if (g_file_test (path, G_FILE_TEST_EXISTS))
    {
      /* Opens the folder with the log selected. */
      file    = g_file_new_for_path (path);
      success = gimp_file_show_in_file_manager (file, &error);
      g_object_unref (file);
    }
  else
    {
      gchar *uri;

      g_mkdir_with_parents (priv->directory, 0700);

      uri     = g_filename_to_uri (priv->directory, NULL, &error);
      success = uri && g_app_info_launch_default_for_uri (uri, NULL, &error);
      g_free (uri);
    }

  if (! success)
    {
      gimp_message (priv->gimp, G_OBJECT (activity), GIMP_MESSAGE_ERROR,
                    _("Can't show the folder %s: %s"),
                    gimp_filename_to_utf8 (priv->directory),
                    error ? error->message : "");
      g_clear_error (&error);
    }

  g_free (path);
}
