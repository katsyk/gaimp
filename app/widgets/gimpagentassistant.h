/* GAIMP - AI-native image editor
 * Copyright (C) 2026 The GAIMP authors
 *
 * gimpagentassistant.h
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

#pragma once

#include "gimpeditor.h"


/* Rows kept in the view; older ones are dropped. */
#define GIMP_AGENT_ASSISTANT_MAX_ROWS 2000


#define GIMP_TYPE_AGENT_ASSISTANT            (gimp_agent_assistant_get_type ())
#define GIMP_AGENT_ASSISTANT(obj)            (G_TYPE_CHECK_INSTANCE_CAST ((obj), GIMP_TYPE_AGENT_ASSISTANT, GimpAgentAssistant))
#define GIMP_AGENT_ASSISTANT_CLASS(klass)    (G_TYPE_CHECK_CLASS_CAST ((klass), GIMP_TYPE_AGENT_ASSISTANT, GimpAgentAssistantClass))
#define GIMP_IS_AGENT_ASSISTANT(obj)         (G_TYPE_CHECK_INSTANCE_TYPE ((obj), GIMP_TYPE_AGENT_ASSISTANT))
#define GIMP_IS_AGENT_ASSISTANT_CLASS(klass) (G_TYPE_CHECK_CLASS_TYPE ((klass), GIMP_TYPE_AGENT_ASSISTANT))
#define GIMP_AGENT_ASSISTANT_GET_CLASS(obj)  (G_TYPE_INSTANCE_GET_CLASS ((obj), GIMP_TYPE_AGENT_ASSISTANT, GimpAgentAssistantClass))


typedef struct _GimpAgentAssistantClass   GimpAgentAssistantClass;
typedef struct _GimpAgentAssistantPrivate GimpAgentAssistantPrivate;

struct _GimpAgentAssistant
{
  GimpEditor                 parent_instance;

  GimpAgentAssistantPrivate *priv;
};

struct _GimpAgentAssistantClass
{
  GimpEditorClass  parent_class;
};


GType       gimp_agent_assistant_get_type   (void);

GtkWidget * gimp_agent_assistant_new        (GimpContext        *context);

/* Puts @text in the prompt box (unless a run is going on) and focuses
 * it, the cursor at the end.
 */
void        gimp_agent_assistant_set_prompt (GimpAgentAssistant *assistant,
                                             const gchar        *text);

/* Shows the AI Assistant dockable and starts a prompt about @layer (or,
 * if NULL, @image).
 */
void        gimp_agent_assistant_ask        (Gimp               *gimp,
                                             GdkMonitor         *monitor,
                                             GimpImage          *image,
                                             GimpLayer          *layer);
