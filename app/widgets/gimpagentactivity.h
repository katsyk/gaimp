/* GAIMP - AI-native image editor
 * Copyright (C) 2026 The GAIMP authors
 *
 * gimpagentactivity.h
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

#pragma once

#include "gimpeditor.h"


/* Rows kept in the view; older ones are dropped (the log keeps them). */
#define GIMP_AGENT_ACTIVITY_MAX_ROWS 1000


#define GIMP_TYPE_AGENT_ACTIVITY            (gimp_agent_activity_get_type ())
#define GIMP_AGENT_ACTIVITY(obj)            (G_TYPE_CHECK_INSTANCE_CAST ((obj), GIMP_TYPE_AGENT_ACTIVITY, GimpAgentActivity))
#define GIMP_AGENT_ACTIVITY_CLASS(klass)    (G_TYPE_CHECK_CLASS_CAST ((klass), GIMP_TYPE_AGENT_ACTIVITY, GimpAgentActivityClass))
#define GIMP_IS_AGENT_ACTIVITY(obj)         (G_TYPE_CHECK_INSTANCE_TYPE ((obj), GIMP_TYPE_AGENT_ACTIVITY))
#define GIMP_IS_AGENT_ACTIVITY_CLASS(klass) (G_TYPE_CHECK_CLASS_TYPE ((klass), GIMP_TYPE_AGENT_ACTIVITY))
#define GIMP_AGENT_ACTIVITY_GET_CLASS(obj)  (G_TYPE_INSTANCE_GET_CLASS ((obj), GIMP_TYPE_AGENT_ACTIVITY, GimpAgentActivityClass))


typedef struct _GimpAgentActivityClass   GimpAgentActivityClass;
typedef struct _GimpAgentActivityPrivate GimpAgentActivityPrivate;

struct _GimpAgentActivity
{
  GimpEditor                parent_instance;

  GimpAgentActivityPrivate *priv;
};

struct _GimpAgentActivityClass
{
  GimpEditorClass  parent_class;
};


GType       gimp_agent_activity_get_type (void);

GtkWidget * gimp_agent_activity_new      (Gimp *gimp);
