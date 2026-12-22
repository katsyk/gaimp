/* GAIMP - AI-native image editor
 * Copyright (C) 2026 The GAIMP authors
 *
 * preferences-dialog-agents.h
 * The "AI Agents" page of the Preferences dialog.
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


/* Adds the page as a top-level page of @prefs_box.  The page edits a copy
 * of the gaimp-mcp bridge's settings.json; nothing is written until
 * prefs_agents_apply().
 */
void       prefs_agents_page_add (Gimp         *gimp,
                                  GtkWidget    *dialog,
                                  GimpPrefsBox *prefs_box);

/* Writes settings.json if the page changed anything.  An invalid file is
 * only replaced if the page was shown and edited, and is first kept as
 * settings.json.bak.  Returns TRUE if it was written (the change takes
 * effect after restarting GAIMP).  Errors are shown to the user.
 */
gboolean   prefs_agents_apply    (GtkWidget    *dialog);

/* Puts the page back to the bridge's defaults (not saved until applied). */
void       prefs_agents_reset    (GtkWidget    *dialog);
