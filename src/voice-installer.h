/*
 * Copyright (C) 2026 Grigory Tuboltsev <gtubolcev@gmail.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

#ifndef __VOICE_INSTALLER_H__
#define __VOICE_INSTALLER_H__

#include <gtk/gtk.h>

G_BEGIN_DECLS

typedef void (*VoiceInstallerChanged) (gpointer data);

gboolean  voice_installer_valid_key (const gchar *key);
gchar    *voice_installer_user_dir  (void);

gboolean  voice_installer_has_source (const gchar           *module);
/* the argv that prints the catalogue of @module, or NULL: a local list */
gchar   **voice_installer_catalogue_command (const gchar     *module);
void      voice_installer_show      (GtkWindow             *parent,
                                     const gchar           *module,
                                     const gchar           *language,
                                     VoiceInstallerChanged  changed,
                                     gpointer               data);

G_END_DECLS

#endif /* !__VOICE_INSTALLER_H__ */
