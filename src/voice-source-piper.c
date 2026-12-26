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

/*
 * Piper voices for audiocpp.
 *
 * The work is done by piper-voices.py of speech-dispatcher-audiocpp (download,
 * check, conversion to GGUF into ~/.local/share/audiocpp-tts); here is only the
 * list, voices.json of the Piper voice collection (rhasspy/piper-voices on
 * Hugging Face) at the revision the script is pinned to. The licence of a voice
 * is the "License:" line of its MODEL_CARD there.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <string.h>
#include <unistd.h>

#include <glib/gstdio.h>
#ifdef HAVE_XFCE
#include <libxfce4util/libxfce4util.h>
#else
#include <glib/gi18n.h>
#endif

#include "lang-names.h"
#include "voice-installer-private.h"

#define COLLECTION_URL "https://huggingface.co/rhasspy/piper-voices/resolve/main/"
/* must be the revision piper-voices.py is pinned to */
#define PINNED_URL "https://huggingface.co/rhasspy/piper-voices/resolve/97f2183611472245675bc257b5849a85ad0e853e/"
#define ACPP_HELPER "/usr/share/speech-dispatcher-audiocpp/piper-voices.py"
#define ACPP_SYSTEM_DIR "/usr/share/audiocpp-tts"

#define CARD_MAX_SIZE (64 * 1024)

typedef struct
{
  gchar *key;
  gchar *card;        /* path of the MODEL_CARD in the collection */
  gchar *onnx;        /* path of the model in the collection */
  gchar *onnx_md5;
  gchar *config;      /* path of its .onnx.json */
  gchar *config_md5;
} PiperVoice;

typedef struct
{
  GHashTable *licences;   /* MODEL_CARD path -> licence */
} PiperData;

/* "ru_RU-dmitri-medium": letters, digits and "_" in three parts. Keys come
 * from the network and end up in file names and URLs. */
gboolean
voice_installer_valid_key (const gchar *key)
{
  return key != NULL
         && strlen (key) < 100
         && g_regex_match_simple ("^[a-zA-Z]{2,3}_[a-zA-Z]{2}-[a-zA-Z0-9_]+-(x_low|low|medium|high)$",
                                  key, G_REGEX_DOLLAR_ENDONLY, 0);
}



static gpointer
piper_new_data (void)
{
  PiperData *data = g_new0 (PiperData, 1);

  data->licences = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  return data;
}



static void
piper_free_data (gpointer data)
{
  PiperData *piper = data;

  g_hash_table_unref (piper->licences);
  g_free (piper);
}



static void
piper_free_voice (gpointer data)
{
  PiperVoice *voice = data;

  g_free (voice->key);
  g_free (voice->card);
  g_free (voice->onnx);
  g_free (voice->onnx_md5);
  g_free (voice->config);
  g_free (voice->config_md5);
  g_free (voice);
}



/* ------------------------------------------------------------- licences */

typedef struct
{
  Installer *in;
  gchar     *card;
} CardRequest;

static void piper_licence (Installer *in, gpointer data);

static void
piper_card_done (GObject      *source,
                 GAsyncResult *result,
                 gpointer      data)
{
  CardRequest *request = data;
  Installer   *in = request->in;
  PiperData   *piper = in->data;
  SoupMessage *msg = soup_session_get_async_result_message (SOUP_SESSION (source), result);
  GBytes      *bytes;
  gchar       *licence = NULL;

  bytes = soup_session_send_and_read_finish (SOUP_SESSION (source), result, NULL);
  if (bytes != NULL && installer_http_ok (msg, NULL)
      && g_bytes_get_size (bytes) <= CARD_MAX_SIZE)
    {
      gsize        length;
      const gchar *card = g_bytes_get_data (bytes, &length);

      licence = vi_licence_line (card, length);
    }

  if (installer_answered (msg, bytes))
    {
      /* not found also counts: it is not asked for again */
      g_hash_table_replace (piper->licences, request->card,
                            licence != NULL ? licence : g_strdup (_("not stated")));
      if (!in->closed)
        piper_licence (in, installer_selected (in));
    }
  else
    {
      PiperVoice *voice = in->closed ? NULL : installer_selected (in);

      /* offline or the server's trouble: asked again next time */
      g_hash_table_remove (piper->licences, request->card);
      if (voice != NULL && g_strcmp0 (voice->card, request->card) == 0)
        installer_set_licence (in, _("could not be checked"));
      g_free (request->card);
    }
  if (bytes != NULL)
    g_bytes_unref (bytes);
  installer_unref (in);
  g_free (request);
}



/* The licence of the selected voice, fetched once per voice */
static void
piper_licence (Installer *in,
               gpointer   data)
{
  PiperVoice  *voice = data;
  PiperData   *piper = in->data;
  const gchar *licence;

  if (voice == NULL)
    {
      installer_set_licence (in, NULL);
      return;
    }
  if (voice->card == NULL)
    {
      installer_set_licence (in, _("not stated"));
      return;
    }

  licence = g_hash_table_lookup (piper->licences, voice->card);
  if (licence != NULL)
    installer_set_licence (in, licence);
  else
    {
      gchar       *url = g_strconcat (COLLECTION_URL, voice->card, NULL);
      SoupMessage *msg = soup_message_new (SOUP_METHOD_GET, url);

      installer_set_licence (in, "…");
      /* asked for, the answer is on its way */
      g_hash_table_replace (piper->licences, g_strdup (voice->card), g_strdup ("…"));
      if (msg != NULL)
        {
          CardRequest *request = g_new (CardRequest, 1);

          request->in = installer_ref (in);
          request->card = g_strdup (voice->card);
          soup_session_send_and_read_async (in->session, msg, G_PRIORITY_DEFAULT,
                                            in->cancellable, piper_card_done,
                                            request);
          g_object_unref (msg);
        }
      g_free (url);
    }
}



/* ------------------------------------------------------------ catalogue */

/* "ru/ru_RU/dmitri/medium/MODEL_CARD": a relative path without ".." that
 * ends in @suffix */
static gboolean
valid_file_path (const gchar *path,
                 const gchar *suffix)
{
  return g_regex_match_simple ("^[a-zA-Z0-9_]+(/[a-zA-Z0-9_][a-zA-Z0-9_.-]*)*$",
                               path, G_REGEX_DOLLAR_ENDONLY, 0)
         && strstr (path, "..") == NULL
         && g_str_has_suffix (path, suffix);
}



/* the "md5_digest" of a file of voices.json if it looks like one */
static const gchar *
file_md5 (JsonObject *file)
{
  const gchar *md5 = vi_json_string (file, "md5_digest");

  return md5 != NULL && g_regex_match_simple ("^[0-9a-fA-F]{32}$", md5,
                                              G_REGEX_DOLLAR_ENDONLY, 0) ? md5 : NULL;
}



/* The quality names of voices.json, translated */
static const gchar *
piper_quality (const gchar *quality)
{
  if (g_strcmp0 (quality, "x_low") == 0)
    return C_("voice quality", "very low");
  if (g_strcmp0 (quality, "low") == 0)
    return C_("voice quality", "low");
  if (g_strcmp0 (quality, "medium") == 0)
    return C_("voice quality", "medium");
  if (g_strcmp0 (quality, "high") == 0)
    return C_("voice quality", "high");
  return quality;
}



/* One voice of voices.json into the list; FALSE if it is not usable */
static gboolean
piper_add_voice (Installer   *in,
                 const gchar *key,
                 JsonObject  *object)
{
  JsonObject  *language = vi_json_object (object, "language");
  JsonObject  *files = vi_json_object (object, "files");
  const gchar *name = vi_json_string (object, "name");
  const gchar *quality = vi_json_string (object, "quality");
  const gchar *english = vi_json_string (language, "name_english");
  const gchar *country = vi_json_string (language, "country_english");
  const gchar *card = NULL, *onnx = NULL, *onnx_md5 = NULL;
  const gchar *config = NULL, *config_md5 = NULL;
  gchar       *family, *label, *english_label, *onnx_name, *config_name;
  gint64       bytes = 0;
  GList       *members, *l;
  PiperVoice  *voice;

  if (!voice_installer_valid_key (key) || name == NULL || quality == NULL
      || english == NULL || files == NULL)
    return FALSE;

  /* left out for now: not good enough (user, 2026-12-22) */
  if (strcmp (key, "de_DE-eva_k-x_low") == 0)
    return FALSE;
  /* broken in stock Piper, too: speaks gibberish (user, 2026-12-24) */
  if (strcmp (key, "de_DE-mls-medium") == 0)
    return FALSE;

  onnx_name = g_strdup_printf ("/%s.onnx", key);
  config_name = g_strdup_printf ("/%s.onnx.json", key);
  members = json_object_get_members (files);
  for (l = members; l != NULL; l = l->next)
    {
      const gchar *path = l->data;
      JsonObject  *file = vi_json_object (files, path);

      if (valid_file_path (path, onnx_name) && file_md5 (file) != NULL)
        {
          onnx = path;
          onnx_md5 = file_md5 (file);
          bytes = vi_json_int (file, "size_bytes", 0);
        }
      else if (valid_file_path (path, config_name) && file_md5 (file) != NULL)
        {
          config = path;
          config_md5 = file_md5 (file);
        }
      else if (valid_file_path (path, "/MODEL_CARD"))
        card = path;
    }
  g_free (onnx_name);
  g_free (config_name);
  if (onnx == NULL || config == NULL)
    {
      g_list_free (members);
      return FALSE;
    }

  voice = g_new0 (PiperVoice, 1);
  voice->key = g_strdup (key);
  voice->card = g_strdup (card);
  voice->onnx = g_strdup (onnx);
  voice->onnx_md5 = g_strdup (onnx_md5);
  voice->config = g_strdup (config);
  voice->config_md5 = g_strdup (config_md5);
  g_list_free (members);

  family = g_strndup (key, strcspn (key, "_"));
  english_label = country != NULL ? g_strdup_printf ("%s (%s)", english, country)
                                  : g_strdup (english);
  /* "Deutsch (Deutschland)" in the user's language when iso-codes knows it */
  label = lang_names_label (family, vi_json_string (language, "region"), english_label);
  installer_add_voice (in, voice, family, label, name, piper_quality (quality), bytes);
  g_free (family);
  g_free (english_label);
  g_free (label);

  return TRUE;
}



static gboolean
piper_load (Installer  *in,
            JsonNode   *root,
            GError    **error)
{
  JsonObject *object;
  GList      *keys, *l;
  guint       n = 0;

  if (!JSON_NODE_HOLDS_OBJECT (root))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                           _("The list of voices is damaged"));
      return FALSE;
    }

  object = json_node_get_object (root);
  keys = json_object_get_members (object);
  for (l = keys; l != NULL; l = l->next)
    if (piper_add_voice (in, l->data, vi_json_object (object, l->data)))
      n++;
  g_list_free (keys);

  return n > 0;
}



/* ------------------------------------------------------------ audio.cpp */

/* "de_DE-thorsten-medium" -> "piper-de-de-thorsten-medium", the directory
 * piper-voices.py and the voice packages use */
static gchar *
acpp_dir_name (const gchar *key)
{
  gchar *lower = g_ascii_strdown (key, -1);
  gchar *name = g_strconcat ("piper-", g_strdelimit (lower, "_", '-'), NULL);

  g_free (lower);
  return name;
}



static gboolean
acpp_has_voice (const gchar *dir,
                const gchar *name)
{
  gchar    *path = g_build_filename (dir, name, "audiocpp.ini", NULL);
  gboolean  there = g_file_test (path, G_FILE_TEST_IS_REGULAR);

  g_free (path);
  return there;
}



static VoiceState
piper_acpp_state (Installer *in,
                  gpointer   data)
{
  PiperVoice *voice = data;
  gchar      *name = acpp_dir_name (voice->key);
  gchar      *user_dir = g_build_filename (g_get_user_data_dir (), "audiocpp-tts", NULL);
  VoiceState  state = STATE_NONE;

  if (acpp_has_voice (user_dir, name))
    state = STATE_USER;
  else if (acpp_has_voice (ACPP_SYSTEM_DIR, name))
    state = STATE_SYSTEM;

  g_free (user_dir);
  g_free (name);
  return state;
}



static const gchar *
piper_acpp_helper (void)
{
  /* for a test with the source tree */
  const gchar *path = g_getenv ("PIPER_VOICES_HELPER");

  return path != NULL && *path != '\0' ? path : ACPP_HELPER;
}



static void
piper_acpp_install (Installer *in,
                    gpointer   data)
{
  PiperVoice *voice = data;

  vi_helper_install (in, piper_acpp_helper (), voice->key);
}



static gboolean
piper_acpp_remove (Installer *in,
                   gpointer   data,
                   GError   **error)
{
  PiperVoice *voice = data;

  return vi_helper_remove (piper_acpp_helper (), voice->key, error);
}



const VoiceSource voice_source_piper_audiocpp =
{
  /* not a module: speech_page asks for it when the Piper synthesizer of
   * audiocpp is chosen */
  .module          = "audiocpp:piper",
  .module_path     = ACPP_HELPER,
  .title           = N_("Piper Voices"),
  .install_tooltip = N_("Download the voice from the Piper voice collection, "
                        "convert it for audio.cpp and install it for you"),
  .quality_title   = N_("Quality"),
  .note            = N_("Voices of the Piper voice collection. Each one is "
                        "downloaded from its authors, checked and converted "
                        "on this computer; its licence is shown below the "
                        "list."),
  .catalogue_url   = PINNED_URL "voices.json",
  .cache_name      = "piper-voices-97f21836.json",
  .new_data        = piper_new_data,
  .free_data       = piper_free_data,
  .free_voice      = piper_free_voice,
  .load            = piper_load,
  .state           = piper_acpp_state,
  .install         = piper_acpp_install,
  .remove          = piper_acpp_remove,
  .licence         = piper_licence,
};
