/* GIMP - The GNU Image Manipulation Program
 * Copyright (C) 1995 Spencer Kimball and Peter Mattis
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


#define GIMP_ACRONYM \
  _("GAIMP")

/* GAIMP has no separate long name: it is used for the application name,
 * window titles and "--version" output.
 */
#define GIMP_NAME \
  _("GAIMP")

/* Shown in the About dialog. GAIMP is a fork of GIMP; keep the credit. */
#define GIMP_DESCRIPTION \
  _("AI-native image editor based on GIMP, the GNU Image Manipulation Program")

/* The year of the last commit (UTC) will be inserted into this string. */
#define GIMP_COPYRIGHT \
  _("Copyright © 1995-%s\n" \
    "Spencer Kimball, Peter Mattis and the GIMP Development Team")

/* TRANSLATORS: do not end the license URL with a dot, because it would
 * be in the link. Because of technical limitations, make sure the URL
 * ends with a space, a newline or is end of text.
 * Cf. bug 762282.
 */
#define GIMP_LICENSE \
  _("GAIMP is free software: you can redistribute it and/or modify it "   \
    "under the terms of the GNU General Public License as published by " \
    "the Free Software Foundation; either version 3 of the License, or " \
    "(at your option) any later version."                                \
    "\n\n"                                                               \
    "GAIMP is distributed in the hope that it will be useful, "           \
    "but WITHOUT ANY WARRANTY; without even the implied warranty of "    \
    "MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the "     \
    "GNU General Public License for more details."                       \
    "\n\n"                                                               \
    "You should have received a copy of the GNU General Public License " \
    "along with GAIMP. If not, see: https://www.gnu.org/licenses/")
