/* GAIMP - AI-native image editor
 * Copyright (C) 2026 The GAIMP authors
 *
 * gimpagentassistant.c
 * A dockable that runs an installed agent CLI on a prompt.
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

/* "Bring your own agent": GAIMP does not talk to a model itself.  It
 * runs an agent CLI the user installed and connected ("Connect an
 * Agent" in Preferences → AI Agents) in its headless JSON mode, and
 * shows what the CLI prints.  The CLI reaches GAIMP through its own MCP
 * entry, like any other session of it; nothing here ever handles the
 * bridge's token.
 *
 * The CLI runs with an argv (no shell), the same cleaned environment
 * as the Connect commands, in a process group of its own (so Stop also
 * reaches whatever it started), with stdin on /dev/null and a GAIMP
 * owned working folder.  Its output is read asynchronously and parsed
 * line by line (gimpagentassistantstream.c).
 */

#include "config.h"

#include <string.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/stat.h>

#ifndef G_OS_WIN32
#include <unistd.h>
#endif

#include <glib/gstdio.h>
#include <gegl.h>
#include <gtk/gtk.h>
#include <json-glib/json-glib.h>
#include <gdk/gdkkeysyms.h>

#include "libgimpbase/gimpbase.h"
#include "libgimpwidgets/gimpwidgets.h"

#include "widgets-types.h"

#include "core/gimp.h"
#include "core/gimp-gui.h"
#include "core/gimpcontainer.h"
#include "core/gimpcontext.h"
#include "core/gimpimage.h"
#include "core/gimpimage-undo.h"
#include "core/gimplayer.h"
#include "core/gimpundo.h"
#include "core/gimpundostack.h"

#include "tools/tools-types.h" /* FIXME: widgets should not use tools */
#include "tools/gimptool.h"
#include "tools/gimptoolcontrol.h"
#include "tools/tool_manager.h"

#include "gimpagentassistant.h"
#include "gimpagentbridge.h"
#include "gimpagentconnect.h"
#include "gimpagentassistantstream.h"
#include "gimpdialogfactory.h"
#include "gimphelp-ids.h"
#include "gimpprefsbox.h"
#include "gimpwindowstrategy.h"

#include "gimp-intl.h"


/* The CLI's working folder, under the configuration folder (and not
 * inside the bridge's folder, which holds the access token).
 */
#define ASSISTANT_DIRNAME     "agent-assistant"
/* A run is stopped after this long. */
#define RUN_TIMEOUT_SECONDS   (30 * 60)
/* After the CLI exited, how long whatever it left running may keep its
 * output open before GAIMP stops reading.
 */
#define GRACE_SECONDS         2
#define READ_CHUNK            (64 * 1024)
/* Kept of the CLI's stderr, to explain a failed run. */
#define MAX_STDERR            (16 * 1024)
#define STDERR_LINES          6
/* An appended row (streamed text) is not grown past this. */
#define MAX_ROW_CHARS         (16 * 1024)
#define AGENT_UNDO_PREFIX     "Agent: "


enum
{
  COLUMN_ICON,
  COLUMN_KIND,
  COLUMN_TEXT,
  N_COLUMNS
};


typedef struct
{
  GimpAgentAssistant *assistant;
  GInputStream       *stream;
  guint               run_id;
  gboolean            is_stdout;
} ReadData;

struct _GimpAgentAssistantPrivate
{
  Gimp                 *gimp;
  GimpContext          *context;

  GtkListStore         *store;
  GtkWidget            *view;
  GtkCellRenderer      *text_cell;
  GtkWidget            *backend_combo;
  GtkWidget            *status_label;
  GtkWidget            *setup_button;
  GtkWidget            *prompt_view;
  gchar                *about_prefix;  /* what the last ask inserted */

  GtkWidget            *send_button;
  GtkWidget            *stop_button;
  GtkWidget            *undo_button;
  GtkWidget            *new_button;

  GimpAgentConnectEnv  *env;
  gchar                *programs[GIMP_AGENT_N_BACKENDS];
  gboolean              usable[GIMP_AGENT_N_BACKENDS];
  gboolean              bridge_running;

  /* the run */
  GSubprocess          *process;
  GimpAgentGroup       *group;
  guint                 run_id;
  GimpAgentBackend      run_backend;
  GimpAgentStream      *stream;
  GCancellable         *cancellable;
  GString              *stderr_text;
  gboolean              out_done;
  gboolean              err_done;
  gboolean              wait_done;
  gboolean              stopping;
  gboolean              timed_out;
  gboolean              had_error;
  gboolean              exited;
  gint                  exit_status;
  gint                  term_signal;
  guint                 timeout_id;
  guint                 grace_id;
  gboolean              grace_stopped;

  GtkTreeIter           last_iter;
  gboolean              have_last;
  GimpAgentRowKind      last_kind;

  /* the conversation */
  gchar                *session_id;
  GimpAgentBackend      session_backend;

  /* the last image an agent changed (weak) */
  GimpImage            *agent_image;

  gboolean              disposed;
};


static void       gimp_agent_assistant_constructed   (GObject            *object);
static void       gimp_agent_assistant_dispose       (GObject            *object);
static void       gimp_agent_assistant_finalize      (GObject            *object);

static void       gimp_agent_assistant_map           (GtkWidget          *widget);

static void       gimp_agent_assistant_refresh       (GimpAgentAssistant *assistant);
static void       gimp_agent_assistant_update        (GimpAgentAssistant *assistant);
static void       gimp_agent_assistant_update_undo   (GimpAgentAssistant *assistant);
static gboolean   undo_query_tooltip                 (GtkWidget          *button,
                                                      gint                x,
                                                      gint                y,
                                                      gboolean            keyboard_mode,
                                                      GtkTooltip         *tooltip,
                                                      GimpAgentAssistant *assistant);
static GimpAgentBackend
                  gimp_agent_assistant_backend       (GimpAgentAssistant *assistant);

static void       gimp_agent_assistant_add_rows      (GimpAgentAssistant *assistant,
                                                      GPtrArray          *rows);
static void       gimp_agent_assistant_add_row       (GimpAgentAssistant *assistant,
                                                      GimpAgentRowKind    kind,
                                                      const gchar        *text);

static void       gimp_agent_assistant_send          (GimpAgentAssistant *assistant);
static void       gimp_agent_assistant_read          (GimpAgentAssistant *assistant,
                                                      GInputStream       *stream,
                                                      gboolean            is_stdout);
static void       gimp_agent_assistant_check_done    (GimpAgentAssistant *assistant);

static void       gimp_agent_assistant_send_clicked  (GtkWidget          *button,
                                                      GimpAgentAssistant *assistant);
static void       gimp_agent_assistant_stop_clicked  (GtkWidget          *button,
                                                      GimpAgentAssistant *assistant);
static void       gimp_agent_assistant_undo_clicked  (GtkWidget          *button,
                                                      GimpAgentAssistant *assistant);
static void       gimp_agent_assistant_new_clicked   (GtkWidget          *button,
                                                      GimpAgentAssistant *assistant);
static void       gimp_agent_assistant_setup_clicked (GtkWidget          *button,
                                                      GimpAgentAssistant *assistant);
static void       gimp_agent_assistant_image_added   (GimpContainer      *container,
                                                      GimpImage          *image,
                                                      GimpAgentAssistant *assistant);


G_DEFINE_TYPE_WITH_PRIVATE (GimpAgentAssistant, gimp_agent_assistant,
                            GIMP_TYPE_EDITOR)

#define parent_class gimp_agent_assistant_parent_class


static void
gimp_agent_assistant_class_init (GimpAgentAssistantClass *klass)
{
  GObjectClass   *object_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

  object_class->constructed = gimp_agent_assistant_constructed;
  object_class->dispose     = gimp_agent_assistant_dispose;
  object_class->finalize    = gimp_agent_assistant_finalize;

  widget_class->map         = gimp_agent_assistant_map;
}

static void
view_size_allocate (GtkWidget          *view,
                    GtkAllocation      *allocation,
                    GimpAgentAssistant *assistant)
{
  gint width = MAX (allocation->width - 40, 100);
  gint old;

  g_object_get (assistant->priv->text_cell, "wrap-width", &old, NULL);

  if (old != width)
    {
      g_object_set (assistant->priv->text_cell, "wrap-width", width, NULL);
      gtk_tree_view_columns_autosize (GTK_TREE_VIEW (view));
    }
}

static gboolean
prompt_key_press (GtkWidget          *widget,
                  GdkEventKey        *event,
                  GimpAgentAssistant *assistant)
{
  if ((event->keyval == GDK_KEY_Return || event->keyval == GDK_KEY_KP_Enter) &&
      (event->state & GDK_CONTROL_MASK))
    {
      if (gtk_widget_is_sensitive (assistant->priv->send_button))
        gimp_agent_assistant_send (assistant);

      return TRUE;
    }

  return FALSE;
}

static void
backend_changed (GtkComboBox        *combo,
                 GimpAgentAssistant *assistant)
{
  gimp_agent_assistant_update (assistant);
}

static void
gimp_agent_assistant_init (GimpAgentAssistant *assistant)
{
  GimpAgentAssistantPrivate *priv;
  GtkWidget                 *hbox;
  GtkWidget                 *label;
  GtkWidget                 *scrolled_window;
  GtkWidget                 *paned;
  GtkTreeViewColumn         *column;
  GtkCellRenderer           *cell;
  gint                       i;

  assistant->priv = priv = gimp_agent_assistant_get_instance_private (assistant);

  priv->session_backend = GIMP_AGENT_N_BACKENDS;

  /* the backend picker */

  hbox = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);
  gtk_widget_set_margin_start (hbox, 4);
  gtk_widget_set_margin_end (hbox, 4);
  gtk_box_pack_start (GTK_BOX (assistant), hbox, FALSE, FALSE, 0);
  gtk_widget_set_visible (hbox, TRUE);

  label = gtk_label_new_with_mnemonic (_("A_gent:"));
  gtk_box_pack_start (GTK_BOX (hbox), label, FALSE, FALSE, 0);
  gtk_widget_set_visible (label, TRUE);

  priv->backend_combo = gtk_combo_box_text_new ();
  for (i = 0; i < GIMP_AGENT_N_BACKENDS; i++)
    gtk_combo_box_text_append (GTK_COMBO_BOX_TEXT (priv->backend_combo),
                               gimp_agent_backend_id (i),
                               gimp_agent_backend_name (i));
  gtk_combo_box_set_active (GTK_COMBO_BOX (priv->backend_combo), 0);
  gtk_label_set_mnemonic_widget (GTK_LABEL (label), priv->backend_combo);
  gtk_box_pack_start (GTK_BOX (hbox), priv->backend_combo, TRUE, TRUE, 0);
  gtk_widget_set_visible (priv->backend_combo, TRUE);

  g_signal_connect (priv->backend_combo, "changed",
                    G_CALLBACK (backend_changed),
                    assistant);

  priv->setup_button = gtk_button_new_with_mnemonic (_("_Set Up…"));
  gtk_widget_set_tooltip_text (priv->setup_button,
                               _("Open Preferences → AI Agents to install "
                                 "or connect an agent"));
  gtk_box_pack_start (GTK_BOX (hbox), priv->setup_button, FALSE, FALSE, 0);

  g_signal_connect (priv->setup_button, "clicked",
                    G_CALLBACK (gimp_agent_assistant_setup_clicked),
                    assistant);

  priv->status_label = gtk_label_new (NULL);
  gtk_label_set_xalign (GTK_LABEL (priv->status_label), 0.0);
  gtk_label_set_line_wrap (GTK_LABEL (priv->status_label), TRUE);
  gtk_widget_set_margin_start (priv->status_label, 4);
  gtk_widget_set_margin_end (priv->status_label, 4);
  gimp_label_set_attributes (GTK_LABEL (priv->status_label),
                             PANGO_ATTR_SCALE, PANGO_SCALE_SMALL,
                             -1);
  gtk_box_pack_start (GTK_BOX (assistant), priv->status_label, FALSE, FALSE, 0);
  gtk_widget_set_visible (priv->status_label, TRUE);

  paned = gtk_paned_new (GTK_ORIENTATION_VERTICAL);
  gtk_box_pack_start (GTK_BOX (assistant), paned, TRUE, TRUE, 0);
  gtk_widget_set_visible (paned, TRUE);

  /* the conversation */

  priv->store = gtk_list_store_new (N_COLUMNS,
                                    G_TYPE_STRING,  /* icon */
                                    G_TYPE_INT,     /* kind */
                                    G_TYPE_STRING); /* text */

  scrolled_window = gtk_scrolled_window_new (NULL, NULL);
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scrolled_window),
                                  GTK_POLICY_NEVER,
                                  GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_shadow_type (GTK_SCROLLED_WINDOW (scrolled_window),
                                       GTK_SHADOW_IN);
  gtk_widget_set_size_request (scrolled_window, -1, 120);
  gtk_paned_pack1 (GTK_PANED (paned), scrolled_window, TRUE, FALSE);
  gtk_widget_set_visible (scrolled_window, TRUE);

  priv->view = gtk_tree_view_new_with_model (GTK_TREE_MODEL (priv->store));
  g_object_unref (priv->store);

  gtk_tree_view_set_headers_visible (GTK_TREE_VIEW (priv->view), FALSE);
  gtk_tree_view_set_search_column (GTK_TREE_VIEW (priv->view), COLUMN_TEXT);

  cell   = gtk_cell_renderer_pixbuf_new ();
  g_object_set (cell, "yalign", 0.0, NULL);
  column = gtk_tree_view_column_new_with_attributes (NULL, cell,
                                                     "icon-name", COLUMN_ICON,
                                                     NULL);
  gtk_tree_view_append_column (GTK_TREE_VIEW (priv->view), column);

  priv->text_cell = cell = gtk_cell_renderer_text_new ();
  g_object_set (cell,
                "wrap-mode",  PANGO_WRAP_WORD_CHAR,
                "wrap-width", 200,
                "yalign",     0.0,
                NULL);
  column = gtk_tree_view_column_new_with_attributes (NULL, cell,
                                                     "text", COLUMN_TEXT,
                                                     NULL);
  gtk_tree_view_column_set_expand (column, TRUE);
  gtk_tree_view_append_column (GTK_TREE_VIEW (priv->view), column);

  gtk_container_add (GTK_CONTAINER (scrolled_window), priv->view);
  gtk_widget_set_visible (priv->view, TRUE);

  g_signal_connect (priv->view, "size-allocate",
                    G_CALLBACK (view_size_allocate),
                    assistant);

  /* the prompt */

  scrolled_window = gtk_scrolled_window_new (NULL, NULL);
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scrolled_window),
                                  GTK_POLICY_NEVER,
                                  GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_shadow_type (GTK_SCROLLED_WINDOW (scrolled_window),
                                       GTK_SHADOW_IN);
  gtk_widget_set_size_request (scrolled_window, -1, 60);
  gtk_paned_pack2 (GTK_PANED (paned), scrolled_window, FALSE, FALSE);
  gtk_widget_set_visible (scrolled_window, TRUE);

  priv->prompt_view = gtk_text_view_new ();
  gtk_text_view_set_wrap_mode (GTK_TEXT_VIEW (priv->prompt_view),
                               GTK_WRAP_WORD_CHAR);
  gtk_text_view_set_accepts_tab (GTK_TEXT_VIEW (priv->prompt_view), FALSE);
  gtk_widget_set_tooltip_text (priv->prompt_view,
                               _("What the agent should do.  "
                                 "Ctrl+Enter sends it."));
  gtk_container_add (GTK_CONTAINER (scrolled_window), priv->prompt_view);
  gtk_widget_set_visible (priv->prompt_view, TRUE);

  g_signal_connect (priv->prompt_view, "key-press-event",
                    G_CALLBACK (prompt_key_press),
                    assistant);
}

static void
gimp_agent_assistant_constructed (GObject *object)
{
  GimpAgentAssistant        *assistant = GIMP_AGENT_ASSISTANT (object);
  GimpAgentAssistantPrivate *priv      = assistant->priv;

  G_OBJECT_CLASS (parent_class)->constructed (object);

  priv->send_button =
    gimp_editor_add_button (GIMP_EDITOR (assistant),
                            GIMP_ICON_GO_NEXT,
                            _("Send the prompt to the agent (Ctrl+Enter)"),
                            GIMP_HELP_AGENT_ASSISTANT_DIALOG,
                            G_CALLBACK (gimp_agent_assistant_send_clicked),
                            NULL,
                            G_OBJECT (assistant));

  priv->stop_button =
    gimp_editor_add_button (GIMP_EDITOR (assistant),
                            GIMP_ICON_PROCESS_STOP,
                            _("Stop the agent"),
                            GIMP_HELP_AGENT_ASSISTANT_DIALOG,
                            G_CALLBACK (gimp_agent_assistant_stop_clicked),
                            NULL,
                            G_OBJECT (assistant));

  priv->undo_button =
    gimp_editor_add_button (GIMP_EDITOR (assistant),
                            GIMP_ICON_EDIT_UNDO,
                            _("Undo the last agent step"),
                            GIMP_HELP_AGENT_ASSISTANT_DIALOG,
                            G_CALLBACK (gimp_agent_assistant_undo_clicked),
                            NULL,
                            G_OBJECT (assistant));
  g_signal_connect (priv->undo_button, "query-tooltip",
                    G_CALLBACK (undo_query_tooltip),
                    assistant);

  priv->new_button =
    gimp_editor_add_button (GIMP_EDITOR (assistant),
                            GIMP_ICON_DOCUMENT_NEW,
                            _("Start a new conversation"),
                            GIMP_HELP_AGENT_ASSISTANT_DIALOG,
                            G_CALLBACK (gimp_agent_assistant_new_clicked),
                            NULL,
                            G_OBJECT (assistant));
}

static void
gimp_agent_assistant_dispose (GObject *object)
{
  GimpAgentAssistant        *assistant = GIMP_AGENT_ASSISTANT (object);
  GimpAgentAssistantPrivate *priv      = assistant->priv;

  priv->disposed = TRUE;

  /* Closing the dock, or quitting GAIMP, ends the run here and now: a
   * timer would never fire after quit.  SIGTERM, up to a second for the
   * CLI to exit, then SIGKILL to everything it started.
   */
  if (priv->group)
    {
      gimp_agent_group_terminate (priv->group, 1000);
      g_clear_pointer (&priv->group, gimp_agent_group_unref);
    }

  if (priv->cancellable)
    g_cancellable_cancel (priv->cancellable);

  g_clear_handle_id (&priv->timeout_id, g_source_remove);
  g_clear_handle_id (&priv->grace_id, g_source_remove);

  if (priv->gimp)
    {
      g_signal_handlers_disconnect_by_func (priv->gimp->images,
                                            gimp_agent_assistant_image_added,
                                            assistant);
    }

  if (priv->agent_image)
    {
      g_object_remove_weak_pointer (G_OBJECT (priv->agent_image),
                                    (gpointer *) &priv->agent_image);
      priv->agent_image = NULL;
    }

  G_OBJECT_CLASS (parent_class)->dispose (object);
}

static void
gimp_agent_assistant_finalize (GObject *object)
{
  GimpAgentAssistant        *assistant = GIMP_AGENT_ASSISTANT (object);
  GimpAgentAssistantPrivate *priv      = assistant->priv;
  gint                       i;

  /* Every pending read and wait holds a reference on us. */
  g_clear_object (&priv->process);
  g_clear_object (&priv->cancellable);
  g_clear_pointer (&priv->stream, gimp_agent_stream_free);

  if (priv->stderr_text)
    g_string_free (priv->stderr_text, TRUE);

  g_clear_pointer (&priv->env, gimp_agent_connect_env_free);
  g_clear_pointer (&priv->about_prefix, g_free);

  for (i = 0; i < GIMP_AGENT_N_BACKENDS; i++)
    g_free (priv->programs[i]);

  g_free (priv->session_id);

  G_OBJECT_CLASS (parent_class)->finalize (object);
}

static void
gimp_agent_assistant_map (GtkWidget *widget)
{
  GTK_WIDGET_CLASS (parent_class)->map (widget);

  /* An agent may have been installed or connected meanwhile. */
  gimp_agent_assistant_refresh (GIMP_AGENT_ASSISTANT (widget));
}


/*  undo  */

static gboolean
top_undo_is_agent (GimpImage *image)
{
  GimpUndo    *undo;
  const gchar *name;

  if (! image                                    ||
      ! gimp_image_undo_is_enabled (image)       ||
      gimp_image_get_undo_group_count (image) > 0)
    return FALSE;

  undo = gimp_undo_stack_peek (gimp_image_get_undo_stack (image));
  name = undo ? gimp_object_get_name (undo) : NULL;

  return name && g_str_has_prefix (name, AGENT_UNDO_PREFIX);
}

/* The active image if its last step is an agent's, else the last image
 * an agent changed, if its last step still is the agent's.
 */
static GimpImage *
undo_target (GimpAgentAssistant *assistant)
{
  GimpAgentAssistantPrivate *priv  = assistant->priv;
  GimpImage                 *image = gimp_context_get_image (priv->context);

  if (top_undo_is_agent (image))
    return image;

  if (top_undo_is_agent (priv->agent_image))
    return priv->agent_image;

  return NULL;
}

static void
image_undo_event (GimpImage          *image,
                  GimpUndoEvent       event,
                  GimpUndo           *undo,
                  GimpAgentAssistant *assistant)
{
  GimpAgentAssistantPrivate *priv = assistant->priv;

  if (event == GIMP_UNDO_EVENT_UNDO_PUSHED &&
      undo && gimp_object_get_name (undo) &&
      g_str_has_prefix (gimp_object_get_name (undo), AGENT_UNDO_PREFIX) &&
      priv->agent_image != image)
    {
      if (priv->agent_image)
        g_object_remove_weak_pointer (G_OBJECT (priv->agent_image),
                                      (gpointer *) &priv->agent_image);

      priv->agent_image = image;
      g_object_add_weak_pointer (G_OBJECT (image),
                                 (gpointer *) &priv->agent_image);
    }

  gimp_agent_assistant_update_undo (assistant);
}

static void
gimp_agent_assistant_image_added (GimpContainer      *container,
                                  GimpImage          *image,
                                  GimpAgentAssistant *assistant)
{
  g_signal_connect_object (image, "undo-event",
                           G_CALLBACK (image_undo_event),
                           assistant, 0);
}

static void
context_image_changed (GimpContext        *context,
                       GimpImage          *image,
                       GimpAgentAssistant *assistant)
{
  gimp_agent_assistant_update_undo (assistant);
}

#define TOOL_BUSY_TEXT N_("Finish or cancel the current tool first")

/* Whether the active tool has unfinished work on @image.  Edit → Undo
 * would then undo the tool's own last step, or commit or cancel the
 * tool's pending change before undoing the image (the tool's "dirty
 * action").  The agent's step is not what either would undo, and the
 * dock must not finish or throw away the user's work for them, so it
 * leaves the undo to the user until the tool is done.
 */
static gboolean
tool_busy_on (GimpImage *image)
{
  GimpTool    *tool = tool_manager_get_active (image->gimp);
  GimpDisplay *display;

  if (! tool)
    return FALSE;

  display = gimp_tool_has_image (tool, image);
  if (! display)
    return FALSE;

  if (tool_manager_can_undo_active (image->gimp, display))
    return TRUE;

  return (! gimp_tool_control_get_preserve (tool->control) &&
          gimp_tool_control_get_dirty_mask (tool->control) != GIMP_DIRTY_NONE);
}

static void
context_tool_changed (GimpContext        *context,
                      GimpToolInfo       *tool_info,
                      GimpAgentAssistant *assistant)
{
  gimp_agent_assistant_update_undo (assistant);
}

/* The Undo button's tooltip for @image (NULL: nothing to undo). */
static gchar *
undo_tooltip_text (GimpImage *image)
{
  GimpUndo *undo;
  gchar    *name;
  gchar    *image_name;
  gchar    *tip;

  if (! image)
    return g_strdup (_("Undo the last agent step"));

  if (tool_busy_on (image))
    return g_strdup (_(TOOL_BUSY_TEXT));

  undo       = gimp_undo_stack_peek (gimp_image_get_undo_stack (image));
  name       = gimp_agent_display_text (gimp_object_get_name (undo), 80);
  image_name = gimp_agent_display_text (gimp_image_get_display_name (image),
                                        80);
  tip        = g_strdup_printf (_("Undo \"%s\" in %s"), name, image_name);

  g_free (image_name);
  g_free (name);

  return tip;
}

static GimpImage *
undo_button_target (GimpAgentAssistant *assistant)
{
  return assistant->priv->process ? NULL : undo_target (assistant);
}

static void
gimp_agent_assistant_update_undo (GimpAgentAssistant *assistant)
{
  GimpAgentAssistantPrivate *priv = assistant->priv;
  GimpImage                 *image;
  gchar                     *tip;

  if (priv->disposed || ! priv->undo_button)
    return;

  image = undo_button_target (assistant);

  /* A tool can finish or cancel its work without any signal the dock
   * sees, so a busy tool does not make the button insensitive (it
   * could stay stuck that way).  A click re-checks and refuses, and
   * the tooltip is recomputed each time it is shown.
   */
  gtk_widget_set_sensitive (priv->undo_button, image != NULL);

  tip = undo_tooltip_text (image);
  gimp_help_set_help_data (priv->undo_button, tip,
                           GIMP_HELP_AGENT_ASSISTANT_DIALOG);
  g_free (tip);
}

static gboolean
undo_query_tooltip (GtkWidget          *button,
                    gint                x,
                    gint                y,
                    gboolean            keyboard_mode,
                    GtkTooltip         *tooltip,
                    GimpAgentAssistant *assistant)
{
  gchar *tip;

  if (assistant->priv->disposed)
    return FALSE;

  /* Set on the tooltip only: changing the widget's tooltip text here
   * would queue another query.
   */
  tip = undo_tooltip_text (undo_button_target (assistant));
  gtk_tooltip_set_text (tooltip, tip);
  g_free (tip);

  return TRUE;
}

static void
gimp_agent_assistant_undo_clicked (GtkWidget          *button,
                                   GimpAgentAssistant *assistant)
{
  GimpImage *image = undo_target (assistant);

  if (image && ! assistant->priv->process)
    {
      if (tool_busy_on (image))
        {
          /* Leave the tool's unfinished work to the user. */
          gimp_agent_assistant_add_row (assistant, GIMP_AGENT_ROW_INFO,
                                        _(TOOL_BUSY_TEXT));
        }
      else if (gimp_image_undo (image))
        {
          /* The image's own undo: an agent's tool call is one undo
           * group.
           */
          gimp_image_flush (image);
        }
    }

  gimp_agent_assistant_update_undo (assistant);
}


/*  backends  */

static gchar *
find_shim (void)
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

static GimpAgentBackend
gimp_agent_assistant_backend (GimpAgentAssistant *assistant)
{
  gint i = gtk_combo_box_get_active (GTK_COMBO_BOX (assistant->priv->backend_combo));

  if (i < 0 || i >= GIMP_AGENT_N_BACKENDS)
    i = 0;

  return i;
}

static void
gimp_agent_assistant_refresh (GimpAgentAssistant *assistant)
{
  GimpAgentAssistantPrivate *priv = assistant->priv;
  GimpAgentServerInfo       *info;
  gchar                     *dir;
  gchar                     *shim;
  gint                       i;
  gint                       first_usable = -1;

  if (! priv->env)
    {
      shim = find_shim ();
      priv->env = gimp_agent_connect_env_new (shim);
      g_free (shim);
    }

  for (i = 0; i < GIMP_AGENT_N_BACKENDS; i++)
    {
      g_clear_pointer (&priv->programs[i], g_free);
      priv->usable[i] = FALSE;
    }

  /* The rows of the picker keep their order; only their state is
   * looked up again.
   */
  for (i = 0; i < GIMP_AGENT_N_BACKENDS; i++)
    {
      GimpAgentClientStatus *status;

      if (! gimp_agent_backend_supported (i))
        continue;

      status = gimp_agent_client_status (gimp_agent_backend_client (i),
                                         priv->env);
      if (status)
        {
          if (status->program)
            priv->programs[i] = g_strdup (status->program);

          priv->usable[i] = (status->program &&
                             g_path_is_absolute (status->program) &&
                             status->state == GIMP_AGENT_CLIENT_CONNECTED &&
                             ! status->disabled);

          gimp_agent_client_status_free (status);
        }

      if (priv->usable[i] && first_usable < 0)
        first_usable = i;
    }

  dir  = g_build_filename (gimp_directory (), GIMP_AGENT_BRIDGE_DIRNAME, NULL);
  info = gimp_agent_server_info_load (dir);
  priv->bridge_running = info && info->running;
  gimp_agent_server_info_free (info);
  g_free (dir);

  /* Pick one that works, if the current one does not. */
  if (! priv->process &&
      ! priv->usable[gimp_agent_assistant_backend (assistant)] &&
      first_usable >= 0)
    {
      gtk_combo_box_set_active (GTK_COMBO_BOX (priv->backend_combo),
                                first_usable);
    }

  gimp_agent_assistant_update (assistant);
}

static void
gimp_agent_assistant_update (GimpAgentAssistant *assistant)
{
  GimpAgentAssistantPrivate *priv    = assistant->priv;
  GimpAgentBackend           backend = gimp_agent_assistant_backend (assistant);
  const gchar               *name    = gimp_agent_backend_name (backend);
  GString                   *status  = g_string_new (NULL);
  gboolean                   running = priv->process != NULL;

  if (priv->disposed)
    {
      g_string_free (status, TRUE);
      return;
    }

  if (running)
    {
      g_string_printf (status, _("%s is working…"),
                       gimp_agent_backend_name (priv->run_backend));
    }
  else if (! priv->env)
    {
      /* Not mapped yet. */
    }
  else if (! gimp_agent_backend_supported (backend))
    {
      g_string_printf (status,
                       _("%s: not supported yet (GAIMP does not know its "
                         "headless output format)."), name);
    }
  else if (priv->usable[backend])
    {
      g_string_printf (status, _("Ready: %s, connected to GAIMP."), name);

      if (priv->session_id && priv->session_backend == backend)
        {
          g_string_append (status, "  ");
          g_string_append (status,
                           _("Send continues the conversation."));
        }
    }
  else if (! priv->programs[backend])
    {
      g_string_printf (status,
                       _("%s is not installed.  Install it, then connect it "
                         "in Preferences → AI Agents."), name);
    }
  else
    {
      g_string_printf (status,
                       _("%s is installed but not connected to GAIMP.  "
                         "Connect it in Preferences → AI Agents."), name);
    }

  if (! running && priv->env && ! priv->bridge_running)
    {
      if (status->len)
        g_string_append_c (status, '\n');

      g_string_append (status,
                       _("The GAIMP bridge is off, so the agent cannot use "
                         "GAIMP's tools.  See Preferences → AI Agents."));
    }

  gtk_label_set_text (GTK_LABEL (priv->status_label), status->str);
  g_string_free (status, TRUE);

  gtk_widget_set_visible (priv->setup_button,
                          ! running && priv->env &&
                          (! priv->usable[backend] || ! priv->bridge_running));

  gtk_widget_set_sensitive (priv->backend_combo, ! running);
  gtk_text_view_set_editable (GTK_TEXT_VIEW (priv->prompt_view), ! running);

  if (priv->send_button)
    {
      gtk_widget_set_sensitive (priv->send_button,
                                ! running && priv->usable[backend]);
      gtk_widget_set_sensitive (priv->stop_button, running);
      gtk_widget_set_sensitive (priv->new_button, ! running);
    }

  gimp_agent_assistant_update_undo (assistant);
}

static void
gimp_agent_assistant_setup_clicked (GtkWidget          *button,
                                    GimpAgentAssistant *assistant)
{
  GtkWidget *dialog;

  dialog = gimp_dialog_factory_dialog_raise (gimp_dialog_factory_get_singleton (),
                                             gimp_widget_get_monitor (button),
                                             NULL,
                                             "gimp-preferences-dialog", -1);

  if (dialog)
    {
      GtkWidget *prefs_box = g_object_get_data (G_OBJECT (dialog),
                                                "prefs-box");

      if (prefs_box)
        gimp_prefs_box_show_page (GIMP_PREFS_BOX (prefs_box),
                                  GIMP_HELP_PREFS_AGENTS);
    }
}


/*  rows  */

static const gchar *
row_icon (GimpAgentRowKind kind)
{
  switch (kind)
    {
    case GIMP_AGENT_ROW_INFO:        return GIMP_ICON_DIALOG_INFORMATION;
    case GIMP_AGENT_ROW_TEXT:        return GIMP_ICON_TOOL_TEXT;
    case GIMP_AGENT_ROW_TOOL_CALL:   return GIMP_ICON_SYSTEM_RUN;
    case GIMP_AGENT_ROW_TOOL_RESULT: return GIMP_ICON_GO_NEXT;
    case GIMP_AGENT_ROW_ERROR:       return GIMP_ICON_DIALOG_ERROR;
    case GIMP_AGENT_ROW_SUMMARY:     return GIMP_ICON_DIALOG_INFORMATION;
    case GIMP_AGENT_ROW_UNPARSED:    return GIMP_ICON_DIALOG_WARNING;
    }

  return NULL;
}

static void
gimp_agent_assistant_scroll_to_end (GimpAgentAssistant *assistant)
{
  GimpAgentAssistantPrivate *priv = assistant->priv;
  GtkTreePath               *path;

  if (! priv->have_last)
    return;

  path = gtk_tree_model_get_path (GTK_TREE_MODEL (priv->store),
                                  &priv->last_iter);
  gtk_tree_view_scroll_to_cell (GTK_TREE_VIEW (priv->view), path,
                                NULL, FALSE, 0.0, 0.0);
  gtk_tree_path_free (path);
}

/* @text is safe to show already (it comes from the stream parser or
 * went through gimp_agent_display_text()).
 */
static void
add_row_internal (GimpAgentAssistant *assistant,
                  GimpAgentRowKind    kind,
                  const gchar        *text,
                  gboolean            append)
{
  GimpAgentAssistantPrivate *priv = assistant->priv;

  if (append && priv->have_last && priv->last_kind == kind)
    {
      gchar *old;

      gtk_tree_model_get (GTK_TREE_MODEL (priv->store), &priv->last_iter,
                          COLUMN_TEXT, &old,
                          -1);

      if (g_utf8_strlen (old, -1) < MAX_ROW_CHARS)
        {
          gchar *joined = g_strconcat (old, text, NULL);

          gtk_list_store_set (priv->store, &priv->last_iter,
                              COLUMN_TEXT, joined,
                              -1);
          g_free (joined);
        }

      g_free (old);
      return;
    }

  gtk_list_store_insert_with_values (priv->store, &priv->last_iter, -1,
                                     COLUMN_ICON, row_icon (kind),
                                     COLUMN_KIND, kind,
                                     COLUMN_TEXT, text,
                                     -1);
  priv->have_last = TRUE;
  priv->last_kind = kind;

  while (gtk_tree_model_iter_n_children (GTK_TREE_MODEL (priv->store), NULL) >
         GIMP_AGENT_ASSISTANT_MAX_ROWS)
    {
      GtkTreeIter first;

      if (! gtk_tree_model_get_iter_first (GTK_TREE_MODEL (priv->store),
                                           &first))
        break;

      gtk_list_store_remove (priv->store, &first);
    }
}

static void
gimp_agent_assistant_add_rows (GimpAgentAssistant *assistant,
                               GPtrArray          *rows)
{
  guint i;

  if (! rows)
    return;

  for (i = 0; i < rows->len; i++)
    {
      GimpAgentRow *row = g_ptr_array_index (rows, i);

      if (row->kind == GIMP_AGENT_ROW_ERROR)
        assistant->priv->had_error = TRUE;

      add_row_internal (assistant, row->kind, row->text, row->append);
    }

  if (rows->len)
    gimp_agent_assistant_scroll_to_end (assistant);

  g_ptr_array_unref (rows);
}

/* For GAIMP's own messages, which may quote untrusted text. */
static void
gimp_agent_assistant_add_row (GimpAgentAssistant *assistant,
                              GimpAgentRowKind    kind,
                              const gchar        *text)
{
  gchar *safe = gimp_agent_display_text (text, 1000);

  add_row_internal (assistant, kind, safe, FALSE);
  gimp_agent_assistant_scroll_to_end (assistant);

  g_free (safe);
}


/*  the run  */

/* <gimpdir>/agent-assistant, made private to the user; NULL if it
 * exists as something else.
 */
static gchar *
assistant_directory (GError **error)
{
  gchar *dir = g_build_filename (gimp_directory (), ASSISTANT_DIRNAME, NULL);

  if (g_mkdir_with_parents (dir, 0700) != 0)
    {
      gint saved = errno;

      g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (saved),
                   _("Cannot create the folder %s: %s"),
                   gimp_filename_to_utf8 (dir), g_strerror (saved));
      g_free (dir);
      return NULL;
    }

#ifndef G_OS_WIN32
  {
    struct stat st;

    if (lstat (dir, &st) != 0 || ! S_ISDIR (st.st_mode) ||
        st.st_uid != getuid ())
      {
        g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_PERM,
                     _("%s is not a folder of your own."),
                     gimp_filename_to_utf8 (dir));
        g_free (dir);
        return NULL;
      }

    if ((st.st_mode & 077) != 0)
      g_chmod (dir, 0700);
  }
#endif

  return dir;
}

static gchar *
build_context (GimpAgentAssistant *assistant)
{
  GimpImage *image = gimp_context_get_image (assistant->priv->context);
  GList     *layers;
  GList     *list;
  GArray    *ids;
  gchar     *context;

  if (! image)
    return gimp_agent_assistant_context (0, NULL, 0, 0, NULL, 0);

  ids    = g_array_new (FALSE, FALSE, sizeof (gint));
  layers = gimp_image_get_selected_layers (image);

  for (list = layers; list; list = g_list_next (list))
    {
      gint id = gimp_item_get_id (GIMP_ITEM (list->data));

      g_array_append_val (ids, id);
    }

  context = gimp_agent_assistant_context (gimp_image_get_id (image),
                                          gimp_image_get_display_name (image),
                                          gimp_image_get_width (image),
                                          gimp_image_get_height (image),
                                          (const gint *) ids->data,
                                          ids->len);
  g_array_free (ids, TRUE);

  return context;
}

static gboolean
run_timeout (gpointer data)
{
  GimpAgentAssistant        *assistant = data;
  GimpAgentAssistantPrivate *priv      = assistant->priv;

  priv->timeout_id = 0;

  if (priv->process && ! priv->wait_done)
    {
      priv->timed_out = TRUE;
      priv->stopping  = TRUE;
      gimp_agent_group_stop (priv->group);
    }

  return G_SOURCE_REMOVE;
}

static gboolean
run_grace (gpointer data)
{
  GimpAgentAssistant        *assistant = data;
  GimpAgentAssistantPrivate *priv      = assistant->priv;

  priv->grace_id = 0;

  if (! priv->cancellable || (priv->out_done && priv->err_done))
    return G_SOURCE_REMOVE;

  if (! priv->grace_stopped)
    {
      /* The CLI has exited, but something it started still holds its
       * output open: stop the group (SIGTERM, SIGKILL a second later),
       * which closes the output, and look again shortly.
       */
      priv->grace_stopped = TRUE;
      gimp_agent_group_stop (priv->group);

      priv->grace_id = g_timeout_add_seconds (GRACE_SECONDS, run_grace,
                                              assistant);
    }
  else
    {
      /* Whatever holds it left the group; stop waiting for it. */
      g_cancellable_cancel (priv->cancellable);
    }

  return G_SOURCE_REMOVE;
}

static void
read_done (GObject      *source,
           GAsyncResult *result,
           gpointer      user_data)
{
  ReadData                  *data      = user_data;
  GimpAgentAssistant        *assistant = data->assistant;
  GimpAgentAssistantPrivate *priv      = assistant->priv;
  GBytes                    *bytes;
  GError                    *error = NULL;

  bytes = g_input_stream_read_bytes_finish (G_INPUT_STREAM (source), result,
                                            &error);

  if (priv->disposed || data->run_id != priv->run_id)
    {
      g_clear_pointer (&bytes, g_bytes_unref);
      g_clear_error (&error);
    }
  else if (bytes && g_bytes_get_size (bytes) > 0)
    {
      gsize         len;
      const gchar  *buf = g_bytes_get_data (bytes, &len);

      if (data->is_stdout)
        {
          gimp_agent_stream_feed (priv->stream, buf, len);
          gimp_agent_assistant_add_rows (assistant,
                                         gimp_agent_stream_take_rows (priv->stream));
        }
      else if (priv->stderr_text->len < MAX_STDERR)
        {
          g_string_append_len (priv->stderr_text, buf,
                               MIN (len, MAX_STDERR - priv->stderr_text->len));
        }

      g_bytes_unref (bytes);

      gimp_agent_assistant_read (assistant, data->stream, data->is_stdout);
    }
  else
    {
      /* End of output, or the read was cancelled or failed. */
      g_clear_pointer (&bytes, g_bytes_unref);
      g_clear_error (&error);

      if (data->is_stdout)
        priv->out_done = TRUE;
      else
        priv->err_done = TRUE;

      gimp_agent_assistant_check_done (assistant);
    }

  g_object_unref (data->stream);
  g_object_unref (data->assistant);
  g_slice_free (ReadData, data);
}

static void
gimp_agent_assistant_read (GimpAgentAssistant *assistant,
                           GInputStream       *stream,
                           gboolean            is_stdout)
{
  ReadData *data = g_slice_new0 (ReadData);

  data->assistant = g_object_ref (assistant);
  data->stream    = g_object_ref (stream);
  data->run_id    = assistant->priv->run_id;
  data->is_stdout = is_stdout;

  g_input_stream_read_bytes_async (stream, READ_CHUNK, G_PRIORITY_DEFAULT,
                                   assistant->priv->cancellable,
                                   read_done, data);
}

static void
wait_done (GObject      *source,
           GAsyncResult *result,
           gpointer      user_data)
{
  GimpAgentAssistant        *assistant = user_data;
  GimpAgentAssistantPrivate *priv      = assistant->priv;
  GSubprocess               *process   = G_SUBPROCESS (source);
  GError                    *error     = NULL;

  if (g_subprocess_wait_finish (process, result, &error) &&
      ! priv->disposed && process == priv->process)
    {
      priv->wait_done = TRUE;

#ifndef G_OS_WIN32
      if (g_subprocess_get_if_exited (process))
        {
          priv->exited      = TRUE;
          priv->exit_status = g_subprocess_get_exit_status (process);
        }
      else if (g_subprocess_get_if_signaled (process))
        {
          priv->term_signal = g_subprocess_get_term_sig (process);
        }
#else
      priv->exited      = TRUE;
      priv->exit_status = g_subprocess_get_exit_status (process);
#endif

      g_clear_handle_id (&priv->timeout_id, g_source_remove);

      if (! (priv->out_done && priv->err_done))
        priv->grace_id = g_timeout_add_seconds (GRACE_SECONDS, run_grace,
                                                assistant);

      gimp_agent_assistant_check_done (assistant);
    }

  g_clear_error (&error);
  g_object_unref (assistant);
}

static void
add_stderr_tail (GimpAgentAssistant *assistant)
{
  GimpAgentAssistantPrivate *priv = assistant->priv;
  gchar                    **lines;
  gint                       n;
  gint                       i;

  if (! priv->stderr_text || ! priv->stderr_text->len)
    return;

  lines = g_strsplit (priv->stderr_text->str, "\n", -1);
  n     = g_strv_length (lines);

  for (i = MAX (0, n - STDERR_LINES); i < n; i++)
    {
      g_strstrip (lines[i]);

      if (*lines[i])
        gimp_agent_assistant_add_row (assistant, GIMP_AGENT_ROW_ERROR,
                                      lines[i]);
    }

  g_strfreev (lines);
}

static void
gimp_agent_assistant_check_done (GimpAgentAssistant *assistant)
{
  GimpAgentAssistantPrivate *priv = assistant->priv;
  const gchar               *session;

  if (priv->disposed || ! priv->process ||
      ! (priv->out_done && priv->err_done && priv->wait_done))
    return;

  g_clear_handle_id (&priv->grace_id, g_source_remove);
  g_clear_handle_id (&priv->timeout_id, g_source_remove);

  gimp_agent_stream_finish (priv->stream);
  gimp_agent_assistant_add_rows (assistant,
                                 gimp_agent_stream_take_rows (priv->stream));

  session = gimp_agent_stream_session_id (priv->stream);
  if (session && gimp_agent_backend_can_resume (priv->run_backend))
    {
      g_free (priv->session_id);
      priv->session_id      = g_strdup (session);
      priv->session_backend = priv->run_backend;
    }

  if (priv->timed_out)
    {
      gchar *msg = g_strdup_printf (_("Stopped: the agent ran for more than "
                                      "%d minutes."),
                                    RUN_TIMEOUT_SECONDS / 60);

      gimp_agent_assistant_add_row (assistant, GIMP_AGENT_ROW_ERROR, msg);
      g_free (msg);
    }
  else if (priv->stopping)
    {
      gimp_agent_assistant_add_row (assistant, GIMP_AGENT_ROW_INFO,
                                    _("Stopped."));
    }
  else if (! priv->exited || priv->exit_status != 0)
    {
      gchar *msg;

      if (priv->exited)
        msg = g_strdup_printf (_("%s exited with status %d."),
                               gimp_agent_backend_name (priv->run_backend),
                               priv->exit_status);
      else
        msg = g_strdup_printf (_("%s was ended by signal %d."),
                               gimp_agent_backend_name (priv->run_backend),
                               priv->term_signal);

      gimp_agent_assistant_add_row (assistant, GIMP_AGENT_ROW_ERROR, msg);
      g_free (msg);

      add_stderr_tail (assistant);
    }

  /* The run is over: stop anything the CLI left running in the
   * background (SIGTERM now, SIGKILL a second later; the pending kill
   * keeps the group until then).
   */
  gimp_agent_group_stop (priv->group);
  g_clear_pointer (&priv->group, gimp_agent_group_unref);

  g_clear_object (&priv->process);
  g_clear_object (&priv->cancellable);
  g_clear_pointer (&priv->stream, gimp_agent_stream_free);
  g_string_free (priv->stderr_text, TRUE);
  priv->stderr_text = NULL;

  gimp_agent_assistant_update (assistant);
}

static void
gimp_agent_assistant_send (GimpAgentAssistant *assistant)
{
  GimpAgentAssistantPrivate *priv    = assistant->priv;
  GimpAgentBackend           backend = gimp_agent_assistant_backend (assistant);
  GtkTextBuffer             *buffer;
  GtkTextIter                start, end;
  gchar                     *text;
  gchar                     *context;
  gchar                     *prompt;
  gchar                     *cwd;
  gchar                    **argv;
  const gchar               *session = NULL;
  GError                    *error   = NULL;

  if (priv->process || ! priv->usable[backend] || ! priv->programs[backend])
    return;

  buffer = gtk_text_view_get_buffer (GTK_TEXT_VIEW (priv->prompt_view));
  gtk_text_buffer_get_bounds (buffer, &start, &end);
  text = gtk_text_buffer_get_text (buffer, &start, &end, FALSE);
  g_strstrip (text);

  if (! *text)
    {
      g_free (text);
      return;
    }

  cwd = assistant_directory (&error);
  if (! cwd)
    {
      gimp_agent_assistant_add_row (assistant, GIMP_AGENT_ROW_ERROR,
                                    error->message);
      g_clear_error (&error);
      g_free (text);
      return;
    }

  if (priv->session_id && priv->session_backend == backend)
    session = priv->session_id;

  context = build_context (assistant);
  prompt  = gimp_agent_assistant_prompt (context, text);
  argv    = gimp_agent_backend_argv (backend, priv->programs[backend],
                                     prompt, session);

  /* What the user asked, as it was sent (the context line included). */
  {
    gchar **lines = g_strsplit (prompt, "\n", -1);
    gchar  *shown = g_strjoinv (" ", lines);

    gimp_agent_assistant_add_row (assistant, GIMP_AGENT_ROW_INFO, shown);
    g_free (shown);
    g_strfreev (lines);
  }

  priv->run_id++;
  priv->run_backend = backend;
  priv->out_done    = FALSE;
  priv->err_done    = FALSE;
  priv->wait_done   = FALSE;
  priv->stopping    = FALSE;
  priv->timed_out   = FALSE;
  priv->had_error   = FALSE;
  priv->exited      = FALSE;
  priv->exit_status = 0;
  priv->term_signal = 0;
  priv->grace_stopped = FALSE;

  /* stdin is /dev/null: a CLI that asks a question cannot hang. */
  priv->process = gimp_agent_process_spawn ((const gchar * const *) argv,
                                            priv->env,
                                            G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                            G_SUBPROCESS_FLAGS_STDERR_PIPE,
                                            cwd, &priv->group, &error);
  g_strfreev (argv);
  g_free (prompt);
  g_free (context);
  g_free (cwd);

  if (! priv->process)
    {
      gchar *msg = g_strdup_printf (_("Could not start %s: %s"),
                                    gimp_agent_backend_name (backend),
                                    error->message);

      gimp_agent_assistant_add_row (assistant, GIMP_AGENT_ROW_ERROR, msg);
      g_free (msg);
      g_clear_error (&error);
      g_free (text);
      return;
    }

  gtk_text_buffer_set_text (buffer, "", -1);
  g_free (text);

  priv->stream      = gimp_agent_stream_new (backend,
                                             GIMP_AGENT_ASSISTANT_MAX_LINE);
  priv->stderr_text = g_string_new (NULL);
  priv->cancellable = g_cancellable_new ();

  gimp_agent_assistant_read (assistant,
                             g_subprocess_get_stdout_pipe (priv->process),
                             TRUE);
  gimp_agent_assistant_read (assistant,
                             g_subprocess_get_stderr_pipe (priv->process),
                             FALSE);

  g_subprocess_wait_async (priv->process, NULL, wait_done,
                           g_object_ref (assistant));

  priv->timeout_id = g_timeout_add_seconds (RUN_TIMEOUT_SECONDS, run_timeout,
                                            assistant);

  gimp_agent_assistant_update (assistant);
}

static void
gimp_agent_assistant_send_clicked (GtkWidget          *button,
                                   GimpAgentAssistant *assistant)
{
  gimp_agent_assistant_send (assistant);
}

static void
gimp_agent_assistant_stop_clicked (GtkWidget          *button,
                                   GimpAgentAssistant *assistant)
{
  GimpAgentAssistantPrivate *priv = assistant->priv;

  if (! priv->process)
    return;

  if (! priv->wait_done)
    priv->stopping = TRUE;

  if (priv->group && ! gimp_agent_group_is_ended (priv->group))
    {
      /* SIGTERM to the CLI and everything it started, SIGKILL a second
       * later; a second click sends SIGKILL right away.  This works the
       * same once the CLI itself has exited.
       */
      gimp_agent_group_stop (priv->group);
    }
  else
    {
      /* All killed, yet something still holds the output open (it left
       * the group): stop reading it.
       */
      g_cancellable_cancel (priv->cancellable);
    }
}

static void
gimp_agent_assistant_new_clicked (GtkWidget          *button,
                                  GimpAgentAssistant *assistant)
{
  GimpAgentAssistantPrivate *priv = assistant->priv;

  if (priv->process)
    return;

  g_clear_pointer (&priv->session_id, g_free);
  priv->session_backend = GIMP_AGENT_N_BACKENDS;

  gtk_list_store_clear (priv->store);
  priv->have_last = FALSE;

  gimp_agent_assistant_update (assistant);
}


/*  public functions  */

GtkWidget *
gimp_agent_assistant_new (GimpContext *context)
{
  GimpAgentAssistant        *assistant;
  GimpAgentAssistantPrivate *priv;
  GList                     *list;

  g_return_val_if_fail (GIMP_IS_CONTEXT (context), NULL);

  assistant = g_object_new (GIMP_TYPE_AGENT_ASSISTANT, NULL);
  priv      = assistant->priv;

  priv->gimp    = context->gimp;
  /* The images the user works on, not those of the dock's own context. */
  priv->context = gimp_get_user_context (priv->gimp);

  g_signal_connect_object (priv->context, "image-changed",
                           G_CALLBACK (context_image_changed),
                           assistant, 0);
  g_signal_connect_object (priv->context, "tool-changed",
                           G_CALLBACK (context_tool_changed),
                           assistant, 0);

  g_signal_connect_object (priv->gimp->images, "add",
                           G_CALLBACK (gimp_agent_assistant_image_added),
                           assistant, 0);

  for (list = gimp_get_image_iter (priv->gimp); list; list = g_list_next (list))
    gimp_agent_assistant_image_added (priv->gimp->images, list->data,
                                      assistant);

  gimp_agent_assistant_update (assistant);

  return GTK_WIDGET (assistant);
}

void
gimp_agent_assistant_set_prompt (GimpAgentAssistant *assistant,
                                 const gchar        *text)
{
  GimpAgentAssistantPrivate *priv;
  GtkTextBuffer             *buffer;
  GtkTextIter                end;

  g_return_if_fail (GIMP_IS_AGENT_ASSISTANT (assistant));

  priv   = assistant->priv;
  buffer = gtk_text_view_get_buffer (GTK_TEXT_VIEW (priv->prompt_view));

  if (! priv->process && text)
    {
      GtkTextIter  start;
      GtkTextIter  stop;
      gchar       *current;
      glong        old_len;

      /* Keep a draft that is already there: the prefix goes in front of
       * it, and the cursor right after the prefix.  An "About …: "
       * prefix an earlier ask put there is replaced, not stacked; the
       * user's own text after it stays.
       */
      gtk_text_buffer_get_bounds (buffer, &start, &stop);
      current = gtk_text_buffer_get_text (buffer, &start, &stop, FALSE);
      old_len = gimp_agent_assistant_about_len (current, priv->about_prefix);
      g_free (current);

      if (old_len > 0)
        {
          gtk_text_buffer_get_start_iter (buffer, &start);
          gtk_text_buffer_get_iter_at_offset (buffer, &stop, old_len);
          gtk_text_buffer_delete (buffer, &start, &stop);
        }

      gtk_text_buffer_get_start_iter (buffer, &start);
      gtk_text_buffer_insert (buffer, &start, text, -1);
      gtk_text_buffer_place_cursor (buffer, &start);

      g_free (priv->about_prefix);
      priv->about_prefix = g_strdup (text);
    }
  else
    {
      gtk_text_buffer_get_end_iter (buffer, &end);
      gtk_text_buffer_place_cursor (buffer, &end);
    }

  gtk_widget_grab_focus (priv->prompt_view);
}

void
gimp_agent_assistant_ask (Gimp       *gimp,
                          GdkMonitor *monitor,
                          GimpImage  *image,
                          GimpLayer  *layer)
{
  GtkWidget *dockable;
  GtkWidget *assistant = NULL;
  gchar     *text;

  g_return_if_fail (GIMP_IS_GIMP (gimp));
  g_return_if_fail (GIMP_IS_IMAGE (image));
  g_return_if_fail (layer == NULL || GIMP_IS_LAYER (layer));

  dockable =
    gimp_window_strategy_show_dockable_dialog (GIMP_WINDOW_STRATEGY (gimp_get_window_strategy (gimp)),
                                               gimp,
                                               gimp_dialog_factory_get_singleton (),
                                               monitor,
                                               "gimp-agent-assistant");

  if (dockable)
    assistant = gtk_bin_get_child (GTK_BIN (dockable));

  if (! assistant || ! GIMP_IS_AGENT_ASSISTANT (assistant))
    return;

  text = gimp_agent_assistant_about (gimp_image_get_id (image),
                                     gimp_image_get_display_name (image),
                                     layer ? gimp_item_get_id (GIMP_ITEM (layer)) : 0,
                                     layer ? gimp_object_get_name (layer) : NULL);

  gimp_agent_assistant_set_prompt (GIMP_AGENT_ASSISTANT (assistant), text);

  g_free (text);
}
