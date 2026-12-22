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

/* Two kinds of backends.
 *
 * "Bring your own agent": an agent CLI the user installed and connected
 * ("Connect an Agent" in Preferences → AI Agents), run in its headless
 * JSON mode.  The CLI reaches GAIMP through its own MCP entry, like any
 * other session of it; nothing here ever handles the bridge's token.
 *
 * Direct providers (Anthropic, OpenAI, xAI, Gemini, an OpenAI-compatible
 * server): the gaimp-assistant helper (plug-ins/gaimp-mcp) runs the
 * model loop.  It gets one JSON request on stdin, keeps the API keys in
 * the OS keyring and reads the bridge's token file itself, calls GAIMP's
 * tools as an MCP client of the bridge, and prints the same kind of JSON
 * events as a CLI.  GAIMP itself never sees the token; an API key the
 * user types passes through here once, on stdin to the helper, and the
 * copies are wiped (see the provider settings dialog below).  Only the
 * model name, the base URL and the image setting are stored, in
 * <gimpdir>/agent-assistant/providers.json.
 *
 * Either runs with an argv (no shell), the same cleaned environment as
 * the Connect commands, in a process group of its own (so Stop also
 * reaches whatever it started), and a GAIMP owned working folder; a CLI
 * gets stdin on /dev/null.  The output is read asynchronously and parsed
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
/* The direct providers' settings (no secrets), in ASSISTANT_DIRNAME. */
#define PROVIDERS_FILENAME    "providers.json"
#define HELPER_NAME           "gaimp-assistant"
/* A key or test request to the helper is stopped after this long. */
#define HELPER_OP_SECONDS     90
/* Bytes kept of a key or test request's output. */
#define HELPER_OP_MAX_OUTPUT  (64 * 1024)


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

typedef struct _HelperOp HelperOp;

/* Called with the helper's parsed answer, or with @failure (safe to
 * show) if it could not be run or gave none.  Not called once the op is
 * cancelled.
 */
typedef void (* HelperOpDone) (GimpAgentAssistant     *assistant,
                               GimpAgentProviderReply *reply,
                               const gchar            *failure);

/* A short key or test request to the helper. */
struct _HelperOp
{
  GimpAgentAssistant *assistant;  /* a reference */
  GSubprocess        *process;
  GimpAgentGroup     *group;
  GCancellable       *cancellable;
  guint               timeout_id;
  gboolean            timed_out;
  HelperOpDone        done;       /* NULL once cancelled */
};

/* The provider settings dialog. */
typedef struct
{
  GtkWidget        *dialog;
  GimpAgentBackend  backend;
  GtkWidget        *key_label;
  GtkWidget        *key_entry;
  GtkWidget        *save_key_button;
  GtkWidget        *clear_key_button;
  GtkWidget        *model_entry;
  GtkWidget        *base_url_entry;
  GtkWidget        *vision_check;
  GtkWidget        *test_button;
  GtkWidget        *result_label;
} ProviderDialog;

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

  /* direct providers */
  gchar                *helper;        /* the gaimp-assistant helper      */
  gint                  key_set[GIMP_AGENT_N_BACKENDS]; /* -1: unknown   */
  gchar                *key_message;   /* why the keys are unknown        */
  HelperOp             *key_op;        /* the has-key query               */
  HelperOp             *dialog_op;     /* the dialog's request            */
  ProviderDialog       *provider_dialog;
  gint                  about_image_id; /* what the last ask was about    */
  gint                  about_layer_id;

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

static gchar *    assistant_directory                (GError            **error);
static void       helper_op_cancel                   (HelperOp           *op,
                                                      gboolean            now);
static void       gimp_agent_assistant_query_keys    (GimpAgentAssistant *assistant);
static void       provider_dialog_open               (GimpAgentAssistant *assistant,
                                                      GimpAgentBackend    backend);
static void       provider_dialog_update             (GimpAgentAssistant *assistant);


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

  for (i = 0; i < GIMP_AGENT_N_BACKENDS; i++)
    priv->key_set[i] = -1;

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

  if (priv->provider_dialog)
    gtk_widget_destroy (priv->provider_dialog->dialog);

  if (priv->key_op)
    {
      helper_op_cancel (priv->key_op, TRUE);
      priv->key_op = NULL;
    }

  if (priv->dialog_op)
    {
      helper_op_cancel (priv->dialog_op, TRUE);
      priv->dialog_op = NULL;
    }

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
  g_free (priv->helper);
  g_free (priv->key_message);

  G_OBJECT_CLASS (parent_class)->finalize (object);
}

static void
gimp_agent_assistant_map (GtkWidget *widget)
{
  GTK_WIDGET_CLASS (parent_class)->map (widget);

  /* An agent may have been installed or connected meanwhile. */
  gimp_agent_assistant_refresh (GIMP_AGENT_ASSISTANT (widget));
  gimp_agent_assistant_query_keys (GIMP_AGENT_ASSISTANT (widget));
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

/* The gaimp-assistant helper: the one installed with GAIMP, else one in
 * PATH.
 */
static gchar *
find_helper (void)
{
  GFile *file;
  gchar *path;

  file = gimp_installation_directory_file ("bin", HELPER_NAME, NULL);
  path = file ? g_file_get_path (file) : NULL;
  g_clear_object (&file);

#ifdef G_OS_WIN32
  /* A Python script, run by an interpreter (see helper_argv()). */
  if (path && g_file_test (path, G_FILE_TEST_IS_REGULAR))
    return path;
#else
  if (path && g_file_test (path, G_FILE_TEST_IS_EXECUTABLE))
    return path;
#endif

  g_free (path);

  return g_find_program_in_path (HELPER_NAME);
}

/* The argv that runs the helper.  On Windows a script is not a program:
 * it is run by the Python that GAIMP ships, else one in PATH.
 */
static gchar **
helper_argv (const gchar *helper)
{
#ifdef G_OS_WIN32
  GFile *file;
  gchar *python;

  file   = gimp_installation_directory_file ("bin", "python.exe", NULL);
  python = file ? g_file_get_path (file) : NULL;
  g_clear_object (&file);

  if (! python || ! g_file_test (python, G_FILE_TEST_IS_REGULAR))
    {
      g_free (python);
      python = g_find_program_in_path ("python3.exe");
    }
  if (! python)
    python = g_find_program_in_path ("python.exe");

  if (python)
    {
      gchar **argv = g_new0 (gchar *, 3);

      argv[0] = python;
      argv[1] = g_strdup (helper);

      return argv;
    }
#endif

  {
    gchar **argv = g_new0 (gchar *, 2);

    argv[0] = g_strdup (helper);

    return argv;
  }
}


/*  provider settings  */

/* What is stored of a direct provider: never its key. */
typedef struct
{
  gchar    *model;
  gchar    *base_url;
  gboolean  vision;
} StoredSettings;

static gchar *
providers_path (void)
{
  return g_build_filename (gimp_directory (), ASSISTANT_DIRNAME,
                           PROVIDERS_FILENAME, NULL);
}

/* The whole file, or NULL. */
static JsonObject *
providers_load_all (void)
{
  JsonParser *parser = json_parser_new ();
  JsonObject *object = NULL;
  gchar      *path   = providers_path ();
  gchar      *data   = NULL;
  gsize       len    = 0;

  if (g_file_get_contents (path, &data, &len, NULL) &&
      len < 64 * 1024 &&
      json_parser_load_from_data (parser, data, len, NULL))
    {
      JsonNode *root = json_parser_get_root (parser);

      if (root && JSON_NODE_HOLDS_OBJECT (root))
        object = json_object_ref (json_node_get_object (root));
    }

  g_free (data);
  g_free (path);
  g_object_unref (parser);

  return object;
}

static gchar *
member_string (JsonObject  *object,
               const gchar *name)
{
  JsonNode *node = json_object_get_member (object, name);

  if (node && JSON_NODE_HOLDS_VALUE (node) &&
      json_node_get_value_type (node) == G_TYPE_STRING)
    {
      const gchar *value = json_node_get_string (node);

      if (value && *value && strlen (value) < 2048 &&
          g_utf8_validate (value, -1, NULL))
        return g_strdup (value);
    }

  return NULL;
}

static void
stored_settings_load (GimpAgentBackend  backend,
                      StoredSettings   *settings)
{
  JsonObject  *all      = providers_load_all ();
  const gchar *provider = gimp_agent_backend_provider (backend);

  memset (settings, 0, sizeof (StoredSettings));

  if (all && provider && json_object_has_member (all, provider))
    {
      JsonNode *node = json_object_get_member (all, provider);

      if (JSON_NODE_HOLDS_OBJECT (node))
        {
          JsonObject *object = json_node_get_object (node);
          JsonNode   *vision = json_object_get_member (object, "vision");

          settings->model    = member_string (object, "model");
          settings->base_url = member_string (object, "base_url");
          settings->vision   = (vision && JSON_NODE_HOLDS_VALUE (vision) &&
                                json_node_get_value_type (vision) ==
                                G_TYPE_BOOLEAN &&
                                json_node_get_boolean (vision));
        }
    }

  if (all)
    json_object_unref (all);
}

static void
stored_settings_clear (StoredSettings *settings)
{
  g_clear_pointer (&settings->model, g_free);
  g_clear_pointer (&settings->base_url, g_free);
}

static gboolean
stored_settings_save (GimpAgentBackend      backend,
                      const StoredSettings *settings,
                      GError              **error)
{
  JsonObject  *all      = providers_load_all ();
  JsonObject  *object   = json_object_new ();
  JsonNode    *root;
  gchar       *data;
  gchar       *path;
  gchar       *dir;
  gboolean     success  = FALSE;

  if (! all)
    all = json_object_new ();

  if (settings->model && *settings->model)
    json_object_set_string_member (object, "model", settings->model);
  if (settings->base_url && *settings->base_url)
    json_object_set_string_member (object, "base_url", settings->base_url);
  json_object_set_boolean_member (object, "vision", settings->vision);

  json_object_set_object_member (all, gimp_agent_backend_provider (backend),
                                 object);

  root = json_node_new (JSON_NODE_OBJECT);
  json_node_take_object (root, all);
  data = json_to_string (root, TRUE);
  json_node_unref (root);

  dir = assistant_directory (error);
  if (dir)
    {
      path    = g_build_filename (dir, PROVIDERS_FILENAME, NULL);
      success = g_file_set_contents_full (path, data, -1,
                                          G_FILE_SET_CONTENTS_CONSISTENT,
                                          0600, error);
      g_free (path);
      g_free (dir);
    }

  g_free (data);

  return success;
}


/*  helper requests  */

static void
helper_op_free (HelperOp *op)
{
  g_clear_handle_id (&op->timeout_id, g_source_remove);

  if (op->group)
    {
      gimp_agent_group_stop (op->group);
      g_clear_pointer (&op->group, gimp_agent_group_unref);
    }

  g_clear_object (&op->process);
  g_clear_object (&op->cancellable);
  g_clear_object (&op->assistant);
  g_slice_free (HelperOp, op);
}

/* Stops @op; its callback is not called.  @now: without the main loop
 * (dispose), SIGTERM then SIGKILL within a second.
 */
static void
helper_op_cancel (HelperOp *op,
                  gboolean  now)
{
  op->done = NULL;

  g_clear_handle_id (&op->timeout_id, g_source_remove);

  if (op->group)
    {
      if (now)
        gimp_agent_group_terminate (op->group, 1000);
      else
        gimp_agent_group_stop (op->group);
    }

  g_cancellable_cancel (op->cancellable);
}

static gboolean
helper_op_timeout (gpointer data)
{
  HelperOp *op = data;

  op->timeout_id = 0;
  op->timed_out  = TRUE;

  if (op->group)
    gimp_agent_group_stop (op->group);

  return G_SOURCE_REMOVE;
}

static void
helper_op_communicated (GObject      *source,
                        GAsyncResult *result,
                        gpointer      user_data)
{
  HelperOp               *op      = user_data;
  GimpAgentAssistant     *assistant = op->assistant;
  GimpAgentProviderReply *reply   = NULL;
  GBytes                 *out     = NULL;
  GError                 *error   = NULL;
  gchar                  *failure = NULL;

  if (g_subprocess_communicate_finish (G_SUBPROCESS (source), result,
                                       &out, NULL, &error))
    {
      gsize        len  = 0;
      const gchar *data = out ? g_bytes_get_data (out, &len) : NULL;

      reply = gimp_agent_provider_reply_parse (data,
                                               MIN (len, HELPER_OP_MAX_OUTPUT));

      if (op->timed_out)
        {
          failure = g_strdup_printf (_("No answer after %d seconds."),
                                     HELPER_OP_SECONDS);
        }
      else if (! reply->message && ! reply->have_test)
        {
          gint i;

          for (i = 0; i < GIMP_AGENT_N_BACKENDS; i++)
            if (reply->key_set[i] >= 0)
              break;

          if (i == GIMP_AGENT_N_BACKENDS)
            failure = g_strdup (_("The gaimp-assistant helper gave no "
                                  "answer."));
        }
    }
  else
    {
      failure = gimp_agent_display_text (error->message, 300);
    }

  g_clear_pointer (&out, g_bytes_unref);
  g_clear_error (&error);

  if (op->done && ! assistant->priv->disposed)
    {
      HelperOpDone done = op->done;

      if (assistant->priv->key_op == op)
        assistant->priv->key_op = NULL;
      if (assistant->priv->dialog_op == op)
        assistant->priv->dialog_op = NULL;

      done (assistant, failure ? NULL : reply, failure);
    }

  g_clear_pointer (&reply, gimp_agent_provider_reply_free);
  g_free (failure);

  helper_op_free (op);
}

/* Runs the helper on @request (taken, and wiped once written).  NULL
 * and @error set if it cannot be started.
 */
static HelperOp *
helper_op_start (GimpAgentAssistant  *assistant,
                 gchar               *request,
                 HelperOpDone         done,
                 GError             **error)
{
  GimpAgentAssistantPrivate *priv = assistant->priv;
  HelperOp                  *op;
  GBytes                    *input;
  gchar                    **argv;
  gchar                     *cwd;

  if (! priv->helper)
    {
      gimp_agent_secret_free (request);
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                           _("The gaimp-assistant helper is not installed."));
      return NULL;
    }

  cwd = assistant_directory (error);
  if (! cwd)
    {
      gimp_agent_secret_free (request);
      return NULL;
    }

  op       = g_slice_new0 (HelperOp);
  argv     = helper_argv (priv->helper);
  op->process = gimp_agent_process_spawn ((const gchar * const *) argv,
                                          priv->env,
                                          G_SUBPROCESS_FLAGS_STDIN_PIPE  |
                                          G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                          G_SUBPROCESS_FLAGS_STDERR_PIPE,
                                          cwd, &op->group, error);
  g_strfreev (argv);
  g_free (cwd);

  if (! op->process)
    {
      gimp_agent_secret_free (request);
      g_slice_free (HelperOp, op);
      return NULL;
    }

  op->assistant   = g_object_ref (assistant);
  op->cancellable = g_cancellable_new ();
  op->done        = done;
  op->timeout_id  = g_timeout_add_seconds (HELPER_OP_SECONDS,
                                           helper_op_timeout, op);

  input = g_bytes_new_with_free_func (request, strlen (request),
                                      (GDestroyNotify) gimp_agent_secret_free,
                                      request);
  g_subprocess_communicate_async (op->process, input, op->cancellable,
                                  helper_op_communicated, op);
  g_bytes_unref (input);

  return op;
}

static void
keys_queried (GimpAgentAssistant     *assistant,
              GimpAgentProviderReply *reply,
              const gchar            *failure)
{
  GimpAgentAssistantPrivate *priv = assistant->priv;
  gint                       i;

  g_clear_pointer (&priv->key_message, g_free);

  if (reply)
    {
      for (i = 0; i < GIMP_AGENT_N_BACKENDS; i++)
        if (gimp_agent_backend_is_direct (i))
          priv->key_set[i] = reply->key_set[i];

      if (reply->error && reply->message)
        priv->key_message = g_strdup (reply->message);
    }
  else
    {
      priv->key_message = g_strdup (failure);
    }

  gimp_agent_assistant_refresh (assistant);
  provider_dialog_update (assistant);
}

/* Asks the helper which providers have a key (it never says the key). */
static void
gimp_agent_assistant_query_keys (GimpAgentAssistant *assistant)
{
  GimpAgentAssistantPrivate *priv = assistant->priv;
  GError                    *error = NULL;
  gchar                     *request;

  if (priv->key_op || ! priv->helper)
    return;

  request = gimp_agent_provider_request (GIMP_AGENT_PROVIDER_HAS_KEY,
                                         GIMP_AGENT_BACKEND_ANTHROPIC,
                                         gimp_directory (), NULL, NULL);

  priv->key_op = helper_op_start (assistant, request, keys_queried, &error);

  if (! priv->key_op)
    {
      g_free (priv->key_message);
      priv->key_message = gimp_agent_display_text (error->message, 300);
      g_clear_error (&error);
    }
}

/* Whether a direct provider is ready to run. */
static gboolean
direct_usable (GimpAgentAssistant *assistant,
               GimpAgentBackend    backend)
{
  GimpAgentAssistantPrivate *priv = assistant->priv;
  StoredSettings             settings;
  gboolean                   usable;

  if (! priv->helper)
    return FALSE;

  if (gimp_agent_backend_needs_key (backend) && priv->key_set[backend] != 1)
    return FALSE;

  stored_settings_load (backend, &settings);

  usable = (gimp_agent_backend_default_model (backend) || settings.model) &&
           (! gimp_agent_backend_has_base_url (backend) || settings.base_url);

  stored_settings_clear (&settings);

  return usable;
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

  /* The helper may have been installed meanwhile, the keys changed
   * somewhere else: look again (the answer updates the dock later).
   */
  if (! priv->key_op)
    {
      g_free (priv->helper);
      priv->helper = find_helper ();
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

      if (gimp_agent_backend_is_direct (i))
        {
          /* Not a CLI: no client status of its own. */
          priv->programs[i] = g_strdup (priv->helper);
          priv->usable[i]   = direct_usable (assistant, i);

          if (priv->usable[i] && first_usable < 0)
            first_usable = i;

          continue;
        }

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

  /* Pick one that works, if the current one does not (but not instead of
   * a direct provider: the user picked that one and sets it up here).
   */
  if (! priv->process &&
      ! priv->usable[gimp_agent_assistant_backend (assistant)] &&
      ! gimp_agent_backend_is_direct (gimp_agent_assistant_backend (assistant)) &&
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
  else if (gimp_agent_backend_is_direct (backend) && ! priv->usable[backend])
    {
      StoredSettings settings;

      stored_settings_load (backend, &settings);

      if (! priv->helper)
        g_string_printf (status,
                         _("%s: the gaimp-assistant helper is not installed "
                           "with GAIMP."), name);
      else if (gimp_agent_backend_needs_key (backend) &&
               priv->key_set[backend] < 0 && priv->key_op)
        g_string_printf (status, _("%s: looking for its API key…"), name);
      else if (gimp_agent_backend_needs_key (backend) &&
               priv->key_set[backend] < 0)
        g_string_printf (status, _("%s: %s"), name,
                         priv->key_message ? priv->key_message :
                         _("cannot tell whether an API key is set."));
      else if (gimp_agent_backend_needs_key (backend) &&
               priv->key_set[backend] == 0)
        g_string_printf (status,
                         _("%s: no API key set.  Add one with Provider…"),
                         name);
      else
        g_string_printf (status,
                         _("%s: set its server address and model with "
                           "Provider…"), name);

      stored_settings_clear (&settings);
    }
  else if (gimp_agent_backend_is_direct (backend))
    {
      StoredSettings  settings;
      const gchar    *model;

      stored_settings_load (backend, &settings);
      model = settings.model ? settings.model :
                               gimp_agent_backend_default_model (backend);

      g_string_printf (status, _("Ready: %s, model %s, with GAIMP's tools."),
                       name, model);
      stored_settings_clear (&settings);

      if (priv->session_id && priv->session_backend == backend)
        {
          g_string_append (status, "  ");
          g_string_append (status,
                           _("Send continues the conversation."));
        }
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

  if (gimp_agent_backend_is_direct (backend))
    {
      /* Key, model and so on: always there for a direct provider. */
      gtk_button_set_label (GTK_BUTTON (priv->setup_button), _("_Provider…"));
      gtk_widget_set_tooltip_text (priv->setup_button,
                                   _("Set the API key, model and server of "
                                     "this provider, and test it"));
      gtk_widget_set_visible (priv->setup_button,
                              ! running && priv->env && priv->helper);
    }
  else
    {
      gtk_button_set_label (GTK_BUTTON (priv->setup_button), _("_Set Up…"));
      gtk_widget_set_tooltip_text (priv->setup_button,
                                   _("Open Preferences → AI Agents to install "
                                     "or connect an agent"));
      gtk_widget_set_visible (priv->setup_button,
                              ! running && priv->env &&
                              (! priv->usable[backend] ||
                               ! priv->bridge_running));
    }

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

  if (gimp_agent_backend_is_direct (gimp_agent_assistant_backend (assistant)))
    {
      provider_dialog_open (assistant,
                            gimp_agent_assistant_backend (assistant));
      return;
    }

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
  else if (gimp_agent_backend_is_direct (priv->run_backend) &&
           priv->had_error && priv->exited)
    {
      /* The helper said what went wrong (an error row is there); its
       * exit status adds nothing.
       */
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

typedef struct
{
  GOutputStream *stream;
  gchar         *request;
} WriteData;

static void
request_written (GObject      *source,
                 GAsyncResult *result,
                 gpointer      user_data)
{
  WriteData *data = user_data;

  /* A failed write (the helper exited, or Stop) shows in its output. */
  g_output_stream_write_all_finish (G_OUTPUT_STREAM (source), result,
                                    NULL, NULL);
  g_output_stream_close (data->stream, NULL, NULL);

  g_object_unref (data->stream);
  gimp_agent_secret_free (data->request);
  g_slice_free (WriteData, data);
}

/* The direct provider request for @prompt.  The image the helper sends
 * a snapshot of: the one the user asked about, else the active one, at
 * the start of a conversation.
 */
static gchar *
direct_request (GimpAgentAssistant *assistant,
                GimpAgentBackend    backend,
                const gchar        *text,
                const gchar        *prompt,
                const gchar        *session)
{
  GimpAgentAssistantPrivate *priv     = assistant->priv;
  GimpAgentProviderSettings  settings = { NULL, };
  StoredSettings             stored;
  GimpImage                 *image    = gimp_context_get_image (priv->context);
  gint                       image_id = 0;
  gint                       layer_id = 0;
  gboolean                   snapshot = FALSE;
  gchar                     *request;

  if (priv->about_image_id > 0 && priv->about_prefix &&
      g_str_has_prefix (text, priv->about_prefix) &&
      gimp_image_get_by_id (priv->gimp, priv->about_image_id))
    {
      image_id = priv->about_image_id;
      layer_id = priv->about_layer_id;
      snapshot = TRUE;
    }
  else if (image)
    {
      image_id = gimp_image_get_id (image);
      snapshot = (session == NULL);
    }

  stored_settings_load (backend, &stored);
  settings.model    = stored.model;
  settings.base_url = stored.base_url;
  settings.vision   = stored.vision;

  request = gimp_agent_backend_request (backend, gimp_directory (), &settings,
                                        prompt, session,
                                        image_id, layer_id, snapshot);
  stored_settings_clear (&stored);

  return request;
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
  gchar                     *request = NULL;
  const gchar               *session = NULL;
  GSubprocessFlags           flags   = (G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                        G_SUBPROCESS_FLAGS_STDERR_PIPE);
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

  if (gimp_agent_backend_is_direct (backend))
    {
      argv    = helper_argv (priv->programs[backend]);
      request = direct_request (assistant, backend, text, prompt, session);
      flags  |= G_SUBPROCESS_FLAGS_STDIN_PIPE;
    }
  else
    {
      argv = gimp_agent_backend_argv (backend, priv->programs[backend],
                                      prompt, session);
    }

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

  /* A CLI's stdin is /dev/null: a CLI that asks a question cannot hang.
   * The helper reads its one request line, then sees the end.
   */
  priv->process = gimp_agent_process_spawn ((const gchar * const *) argv,
                                            priv->env, flags,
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
      if (request)
        gimp_agent_secret_free (request);
      return;
    }

  gtk_text_buffer_set_text (buffer, "", -1);
  g_free (text);

  priv->stream      = gimp_agent_stream_new (backend,
                                             GIMP_AGENT_ASSISTANT_MAX_LINE);
  priv->stderr_text = g_string_new (NULL);
  priv->cancellable = g_cancellable_new ();

  if (request)
    {
      WriteData *data = g_slice_new0 (WriteData);

      data->stream  = g_object_ref (g_subprocess_get_stdin_pipe (priv->process));
      data->request = request;

      g_output_stream_write_all_async (data->stream,
                                       request, strlen (request),
                                       G_PRIORITY_DEFAULT,
                                       priv->cancellable,
                                       request_written, data);
    }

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

/*  the provider settings dialog  */

static void
provider_dialog_update (GimpAgentAssistant *assistant)
{
  GimpAgentAssistantPrivate *priv = assistant->priv;
  ProviderDialog            *pd   = priv->provider_dialog;
  gboolean                   busy;
  const gchar               *text;

  if (! pd)
    return;

  busy = priv->dialog_op != NULL;

  switch (priv->key_set[pd->backend])
    {
    case 1:
      /* Masked: the key itself is never read back. */
      text = _("Set (••••••••)");
      break;

    case 0:
      text = gimp_agent_backend_needs_key (pd->backend) ?
             _("Not set") : _("Not set (none needed for most local servers)");
      break;

    default:
      if (priv->key_op)
        text = _("Checking…");
      else if (priv->key_message)
        text = priv->key_message;
      else
        text = _("Unknown");
      break;
    }

  gtk_label_set_text (GTK_LABEL (pd->key_label), text);

  gtk_widget_set_sensitive (pd->save_key_button, ! busy);
  gtk_widget_set_sensitive (pd->clear_key_button,
                            ! busy && priv->key_set[pd->backend] != 0);
  gtk_widget_set_sensitive (pd->test_button, ! busy);
}

/* Stores what the dialog shows (not the key). */
static void
provider_dialog_save (GimpAgentAssistant *assistant)
{
  ProviderDialog *pd     = assistant->priv->provider_dialog;
  StoredSettings  stored = { NULL, };
  GError         *error  = NULL;

  if (! pd)
    return;

  stored.model = g_strstrip (g_strdup (gtk_entry_get_text (GTK_ENTRY (pd->model_entry))));

  if (pd->base_url_entry)
    stored.base_url = g_strstrip (g_strdup (gtk_entry_get_text (GTK_ENTRY (pd->base_url_entry))));

  if (pd->vision_check)
    stored.vision = gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (pd->vision_check));

  if (! stored_settings_save (pd->backend, &stored, &error))
    {
      gtk_label_set_text (GTK_LABEL (pd->result_label), error->message);
      g_clear_error (&error);
    }

  stored_settings_clear (&stored);
}

static void
provider_dialog_done (GimpAgentAssistant     *assistant,
                      GimpAgentProviderReply *reply,
                      const gchar            *failure)
{
  GimpAgentAssistantPrivate *priv = assistant->priv;
  ProviderDialog            *pd   = priv->provider_dialog;
  gint                       i;

  if (reply)
    {
      for (i = 0; i < GIMP_AGENT_N_BACKENDS; i++)
        if (reply->key_set[i] >= 0)
          priv->key_set[i] = reply->key_set[i];
    }

  if (pd)
    {
      const gchar *message = failure;

      if (! message && reply && reply->message)
        message = reply->message;

      if (! message && reply && pd && reply->key_set[pd->backend] >= 0)
        message = reply->key_set[pd->backend] ? _("The key is saved.") :
                                                _("The key is removed.");

      gtk_label_set_text (GTK_LABEL (pd->result_label),
                          message ? message : "");
    }

  gimp_agent_assistant_refresh (assistant);
  provider_dialog_update (assistant);
}

static void
provider_dialog_run (GimpAgentAssistant    *assistant,
                     GimpAgentProviderMode  mode,
                     const gchar           *key,
                     const gchar           *busy_text)
{
  GimpAgentAssistantPrivate *priv     = assistant->priv;
  ProviderDialog            *pd       = priv->provider_dialog;
  GimpAgentProviderSettings  settings = { NULL, };
  StoredSettings             stored;
  GError                    *error    = NULL;
  gchar                     *request;

  if (! pd || priv->dialog_op)
    return;

  provider_dialog_save (assistant);

  stored_settings_load (pd->backend, &stored);
  settings.model    = stored.model;
  settings.base_url = stored.base_url;
  settings.vision   = stored.vision;

  request = gimp_agent_provider_request (mode, pd->backend, gimp_directory (),
                                         &settings, key);
  stored_settings_clear (&stored);

  priv->dialog_op = helper_op_start (assistant, request,
                                     provider_dialog_done, &error);

  if (priv->dialog_op)
    {
      gtk_label_set_text (GTK_LABEL (pd->result_label), busy_text);
    }
  else
    {
      gtk_label_set_text (GTK_LABEL (pd->result_label), error->message);
      g_clear_error (&error);
    }

  provider_dialog_update (assistant);
}

static void
provider_save_key_clicked (GtkWidget          *button,
                           GimpAgentAssistant *assistant)
{
  ProviderDialog *pd = assistant->priv->provider_dialog;
  gchar          *key;

  key = g_strdup (gtk_entry_get_text (GTK_ENTRY (pd->key_entry)));
  g_strstrip (key);

  /* Out of the entry right away, whether it can be saved or not. */
  gtk_entry_set_text (GTK_ENTRY (pd->key_entry), "");

  if (! *key)
    {
      gtk_label_set_text (GTK_LABEL (pd->result_label),
                          _("Paste the API key into the field first."));
    }
  else if (! gimp_agent_api_key_valid (key))
    {
      gtk_label_set_text (GTK_LABEL (pd->result_label),
                          _("That does not look like an API key: keys are "
                            "8 or more characters without spaces, quotes "
                            "or backslashes.  Nothing was saved."));
    }
  else
    {
      provider_dialog_run (assistant, GIMP_AGENT_PROVIDER_SET_KEY, key,
                           _("Saving the key in the system keyring…"));
    }

  gimp_agent_secret_free (key);
}

static void
provider_clear_key_clicked (GtkWidget          *button,
                            GimpAgentAssistant *assistant)
{
  provider_dialog_run (assistant, GIMP_AGENT_PROVIDER_CLEAR_KEY, NULL,
                       _("Removing the key…"));
}

static void
provider_test_clicked (GtkWidget          *button,
                       GimpAgentAssistant *assistant)
{
  provider_dialog_run (assistant, GIMP_AGENT_PROVIDER_TEST, NULL,
                       _("Testing the connection…"));
}

static void
provider_dialog_response (GtkWidget          *dialog,
                          gint                response_id,
                          GimpAgentAssistant *assistant)
{
  provider_dialog_save (assistant);
  gtk_widget_destroy (dialog);
}

static void
provider_dialog_destroyed (GtkWidget          *dialog,
                           GimpAgentAssistant *assistant)
{
  GimpAgentAssistantPrivate *priv = assistant->priv;

  if (priv->dialog_op)
    {
      helper_op_cancel (priv->dialog_op, priv->disposed);
      priv->dialog_op = NULL;
    }

  if (priv->provider_dialog && priv->provider_dialog->dialog == dialog)
    {
      g_slice_free (ProviderDialog, priv->provider_dialog);
      priv->provider_dialog = NULL;
    }

  if (! priv->disposed)
    gimp_agent_assistant_refresh (assistant);
}

static GtkWidget *
grid_label (GtkWidget   *grid,
            gint         row,
            const gchar *mnemonic,
            GtkWidget   *widget)
{
  GtkWidget *label = gtk_label_new_with_mnemonic (mnemonic);

  gtk_label_set_xalign (GTK_LABEL (label), 1.0);
  gtk_grid_attach (GTK_GRID (grid), label, 0, row, 1, 1);
  gtk_widget_set_visible (label, TRUE);

  if (widget)
    {
      gtk_label_set_mnemonic_widget (GTK_LABEL (label), widget);
      gtk_widget_set_hexpand (widget, TRUE);
      gtk_grid_attach (GTK_GRID (grid), widget, 1, row, 1, 1);
      gtk_widget_set_visible (widget, TRUE);
    }

  return label;
}

static void
provider_dialog_open (GimpAgentAssistant *assistant,
                      GimpAgentBackend    backend)
{
  GimpAgentAssistantPrivate *priv = assistant->priv;
  ProviderDialog            *pd;
  StoredSettings             stored;
  GtkWidget                 *toplevel;
  GtkWidget                 *content;
  GtkWidget                 *grid;
  GtkWidget                 *hbox;
  GtkWidget                 *label;
  gchar                     *title;
  gint                       row = 0;

  if (priv->provider_dialog && priv->provider_dialog->backend == backend)
    {
      gtk_window_present (GTK_WINDOW (priv->provider_dialog->dialog));
      return;
    }

  if (priv->provider_dialog)
    gtk_widget_destroy (priv->provider_dialog->dialog);

  pd = g_slice_new0 (ProviderDialog);
  pd->backend = backend;
  priv->provider_dialog = pd;

  toplevel = gtk_widget_get_toplevel (GTK_WIDGET (assistant));
  title    = g_strdup_printf (_("%s Settings"), gimp_agent_backend_name (backend));

  pd->dialog = gimp_dialog_new (title, "gimp-agent-provider",
                                GTK_IS_WINDOW (toplevel) ? toplevel : NULL,
                                GTK_DIALOG_DESTROY_WITH_PARENT,
                                gimp_standard_help_func,
                                GIMP_HELP_AGENT_ASSISTANT_DIALOG,
                                _("_Close"), GTK_RESPONSE_CLOSE,
                                NULL);
  g_free (title);

  g_signal_connect (pd->dialog, "response",
                    G_CALLBACK (provider_dialog_response),
                    assistant);
  g_signal_connect (pd->dialog, "destroy",
                    G_CALLBACK (provider_dialog_destroyed),
                    assistant);

  content = gtk_dialog_get_content_area (GTK_DIALOG (pd->dialog));

  grid = gtk_grid_new ();
  gtk_grid_set_row_spacing (GTK_GRID (grid), 6);
  gtk_grid_set_column_spacing (GTK_GRID (grid), 6);
  gtk_container_set_border_width (GTK_CONTAINER (grid), 12);
  gtk_box_pack_start (GTK_BOX (content), grid, TRUE, TRUE, 0);
  gtk_widget_set_visible (grid, TRUE);

  /* the key */

  pd->key_label = gtk_label_new (NULL);
  gtk_label_set_xalign (GTK_LABEL (pd->key_label), 0.0);
  gtk_label_set_line_wrap (GTK_LABEL (pd->key_label), TRUE);
  grid_label (grid, row++, _("API key:"), pd->key_label);

  hbox = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);

  pd->key_entry = gtk_entry_new ();
  gtk_entry_set_visibility (GTK_ENTRY (pd->key_entry), FALSE);
  gtk_entry_set_input_purpose (GTK_ENTRY (pd->key_entry),
                               GTK_INPUT_PURPOSE_PASSWORD);
  gtk_entry_set_placeholder_text (GTK_ENTRY (pd->key_entry),
                                  _("Paste a new key"));
  gtk_widget_set_hexpand (pd->key_entry, TRUE);
  gtk_box_pack_start (GTK_BOX (hbox), pd->key_entry, TRUE, TRUE, 0);
  gtk_widget_set_visible (pd->key_entry, TRUE);

  pd->save_key_button = gtk_button_new_with_mnemonic (_("_Save Key"));
  gtk_box_pack_start (GTK_BOX (hbox), pd->save_key_button, FALSE, FALSE, 0);
  gtk_widget_set_visible (pd->save_key_button, TRUE);
  g_signal_connect (pd->save_key_button, "clicked",
                    G_CALLBACK (provider_save_key_clicked),
                    assistant);
  g_signal_connect_swapped (pd->key_entry, "activate",
                            G_CALLBACK (gtk_button_clicked),
                            pd->save_key_button);

  pd->clear_key_button = gtk_button_new_with_mnemonic (_("C_lear Key"));
  gtk_box_pack_start (GTK_BOX (hbox), pd->clear_key_button, FALSE, FALSE, 0);
  gtk_widget_set_visible (pd->clear_key_button, TRUE);
  g_signal_connect (pd->clear_key_button, "clicked",
                    G_CALLBACK (provider_clear_key_clicked),
                    assistant);

  label = grid_label (grid, row++, _("New _key:"), hbox);
  gtk_label_set_mnemonic_widget (GTK_LABEL (label), pd->key_entry);

  label = gtk_label_new (_("Kept in the system keyring, never in GAIMP's "
                           "files.  A saved key cannot be shown again; "
                           "save a new one to replace it."));
  gtk_label_set_xalign (GTK_LABEL (label), 0.0);
  gtk_label_set_line_wrap (GTK_LABEL (label), TRUE);
  gtk_label_set_max_width_chars (GTK_LABEL (label), 50);
  gimp_label_set_attributes (GTK_LABEL (label),
                             PANGO_ATTR_SCALE, PANGO_SCALE_SMALL,
                             -1);
  gtk_grid_attach (GTK_GRID (grid), label, 1, row++, 1, 1);
  gtk_widget_set_visible (label, TRUE);

  /* the model and server */

  stored_settings_load (backend, &stored);

  pd->model_entry = gtk_entry_new ();
  gtk_entry_set_placeholder_text (GTK_ENTRY (pd->model_entry),
                                  gimp_agent_backend_default_model (backend) ?
                                  gimp_agent_backend_default_model (backend) :
                                  _("Required, e.g. llama3.2"));
  if (stored.model)
    gtk_entry_set_text (GTK_ENTRY (pd->model_entry), stored.model);
  grid_label (grid, row++, _("_Model:"), pd->model_entry);

  if (gimp_agent_backend_has_base_url (backend))
    {
      pd->base_url_entry = gtk_entry_new ();
      gtk_entry_set_placeholder_text (GTK_ENTRY (pd->base_url_entry),
                                      "http://127.0.0.1:11434/v1");
      if (stored.base_url)
        gtk_entry_set_text (GTK_ENTRY (pd->base_url_entry), stored.base_url);
      grid_label (grid, row++, _("Server _URL:"), pd->base_url_entry);

      pd->vision_check =
        gtk_check_button_new_with_mnemonic (_("Send _images (the model "
                                              "accepts image input)"));
      gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (pd->vision_check),
                                    stored.vision);
      gtk_grid_attach (GTK_GRID (grid), pd->vision_check, 1, row++, 1, 1);
      gtk_widget_set_visible (pd->vision_check, TRUE);
    }

  stored_settings_clear (&stored);

  /* the test */

  pd->test_button = gtk_button_new_with_mnemonic (_("_Test Connection"));
  gtk_widget_set_halign (pd->test_button, GTK_ALIGN_START);
  gtk_grid_attach (GTK_GRID (grid), pd->test_button, 1, row++, 1, 1);
  gtk_widget_set_visible (pd->test_button, TRUE);
  g_signal_connect (pd->test_button, "clicked",
                    G_CALLBACK (provider_test_clicked),
                    assistant);

  pd->result_label = gtk_label_new (NULL);
  gtk_label_set_xalign (GTK_LABEL (pd->result_label), 0.0);
  gtk_label_set_line_wrap (GTK_LABEL (pd->result_label), TRUE);
  gtk_label_set_max_width_chars (GTK_LABEL (pd->result_label), 50);
  gtk_grid_attach (GTK_GRID (grid), pd->result_label, 1, row++, 1, 1);
  gtk_widget_set_visible (pd->result_label, TRUE);

  provider_dialog_update (assistant);

  gtk_widget_show (pd->dialog);

  if (priv->key_set[backend] < 0)
    gimp_agent_assistant_query_keys (assistant);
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

  /* A direct provider gets a snapshot of what the ask is about. */
  if (! GIMP_AGENT_ASSISTANT (assistant)->priv->process)
    {
      GIMP_AGENT_ASSISTANT (assistant)->priv->about_image_id =
        gimp_image_get_id (image);
      GIMP_AGENT_ASSISTANT (assistant)->priv->about_layer_id =
        layer ? gimp_item_get_id (GIMP_ITEM (layer)) : 0;
    }

  g_free (text);
}
