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

/* The modules of the server, the languages they speak and their voices. */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <stdlib.h>
#include <sys/stat.h>
#include <string.h>

#ifdef HAVE_XFCE
#include <libxfce4ui/libxfce4ui.h>
#include <libxfce4util/libxfce4util.h>
#else
#include <glib/gi18n.h>
#include <unistd.h>
#include <gtk/gtk.h>
#endif
#include <json-glib/json-glib.h>
#include <speech-dispatcher/libspeechd.h>

#include "lang-names.h"

#include "speech-page-private.h"
#include "voice-installer.h"

/* a module still starting lists no voices: ask again this often, this many
 * times (sherpa-onnx with a preloaded model needs several seconds) */
#define RETRY_DELAY_MS 1000
#define RETRY_MAX 20

/* the order matches SPDVoiceType, starting at SPD_MALE1 */
const Choice speech_page_voice_types[N_VOICE_TYPES] =
{
  { "MALE1", N_("Male 1") },
  { "MALE2", N_("Male 2") },
  { "MALE3", N_("Male 3") },
  { "FEMALE1", N_("Female 1") },
  { "FEMALE2", N_("Female 2") },
  { "FEMALE3", N_("Female 3") },
  { "CHILD_MALE", N_("Child, male") },
  { "CHILD_FEMALE", N_("Child, female") },
};

/* modules Speech Dispatcher always adds itself, not a real choice, and the
 * legacy engines, whose voices are no choice next to the others: eSpeak
 * (user, 2026-11-11), Festival, Flite and Pico (user, 2026-11-12); and
 * the ONNX modules linux-tts has retired (user, 2026-12-22), which older
 * installations may still have */
static const gchar *hidden_modules[] = { "dummy", "espeak-ng-fallback",
                                         "espeak", "espeak-ng", "festival",
                                         "flite", "pico", "vosk", "kokoro",
                                         "kokoro-vulkan-rs", "teratts",
                                         "silero", NULL };

static gboolean
speech_page_same_language (const gchar *a,
                           const gchar *b);
static gint
speech_page_compare_strings (gconstpointer a,
                             gconstpointer b);
static const gchar *
speech_page_resolve_voice (SPDVoice   **voices,
                           const gchar *language,
                           const gchar *type);



/* What can be downloaded: a synthesizer with a voice to install for the
 * language is in the lists before any voice of it is installed. Its voice
 * list then holds "Add voices…" alone. */
typedef struct
{
  const gchar *module;    /* without "-vulkan-rs" */
  const gchar *model;     /* interned, as the ids of the synthesizer list */
  const gchar *language;  /* interned, the base code */
} Installable;

/* The languages of the Piper voices at the revision the download window
 * takes them from (voice-source-piper.c) */
static const gchar piper_languages[] =
  "af ar bg bn ca cs cy da de el en es et eu fa fi fr gu he hi hu hy id is "
  "it ja ka kk kn ko ku lb lt lv ml mr ne nl no pl pt ro ru si sk sl sq sr "
  "sv sw ta te th tr uk ur vi zh";

/* The languages with a voice in the list of rhvoice.org (packages-1.14) */
static const gchar rhvoice_languages[] =
  "cs en eo hr ka ky mk ne pl pt ru sk sq sr tk tt uk uz";

static void
speech_page_add_installable (SpeechPage  *page,
                             const gchar *module,
                             const gchar *model,
                             const gchar *language)
{
  Installable *item = g_new (Installable, 1);
  gchar       *base = g_ascii_strdown (language, strcspn (language, "-_"));

  item->module = g_intern_string (module);
  item->model = g_intern_string (model);
  item->language = g_intern_string (base);
  g_ptr_array_add (page->installable, item);

  if (!speech_page_array_has (page->languages, base))
    g_ptr_array_add (page->languages, base);
  else
    g_free (base);
}

static void
speech_page_add_installable_list (SpeechPage  *page,
                                  const gchar *module,
                                  const gchar *model,
                                  const gchar *languages)
{
  gchar **codes = g_strsplit (languages, " ", -1);
  guint   i;

  for (i = 0; codes[i] != NULL; i++)
    speech_page_add_installable (page, module, model, codes[i]);
  g_strfreev (codes);
}

/* The models of the audio.cpp catalogue ("More Models"), from the local
 * list of its helper */
static void
speech_page_add_catalogue (SpeechPage *page)
{
  gchar     **argv = voice_installer_catalogue_command ("audiocpp");
  gchar      *output = NULL;
  gint        status = 0;
  JsonParser *parser;
  JsonNode   *root = NULL;
  JsonNode   *node = NULL;
  guint       i, k;

  if (argv == NULL
      || !g_spawn_sync (NULL, argv, NULL,
                        G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL,
                        NULL, NULL, &output, NULL, &status, NULL)
      || status != 0)
    {
      g_strfreev (argv);
      g_free (output);
      return;
    }
  g_strfreev (argv);

  parser = json_parser_new ();
  if (json_parser_load_from_data (parser, output, -1, NULL))
    root = json_parser_get_root (parser);
  if (root != NULL && JSON_NODE_HOLDS_OBJECT (root))
    node = json_object_get_member (json_node_get_object (root), "models");
  if (node != NULL && JSON_NODE_HOLDS_ARRAY (node))
    {
      JsonArray *models = json_node_get_array (node);

      for (i = 0; i < json_array_get_length (models); i++)
        {
          JsonNode    *entry = json_array_get_element (models, i);
          JsonNode    *model, *languages;
          const gchar *name;

          if (!JSON_NODE_HOLDS_OBJECT (entry))
            continue;
          model = json_object_get_member (json_node_get_object (entry), "model");
          languages = json_object_get_member (json_node_get_object (entry),
                                              "languages");
          if (model == NULL || !JSON_NODE_HOLDS_VALUE (model)
              || (name = json_node_get_string (model)) == NULL
              || languages == NULL || !JSON_NODE_HOLDS_ARRAY (languages))
            continue;
          for (k = 0; k < json_array_get_length (json_node_get_array (languages)); k++)
            {
              JsonNode *code = json_array_get_element (json_node_get_array (languages), k);

              if (JSON_NODE_HOLDS_VALUE (code)
                  && json_node_get_string (code) != NULL)
                speech_page_add_installable (page, "audiocpp", name,
                                             json_node_get_string (code));
            }
        }
    }
  g_object_unref (parser);
  g_free (output);
}

static void
speech_page_scan_installable (SpeechPage *page)
{
  guint i;

  for (i = 0; page->modules != NULL && page->modules[i] != NULL; i++)
    {
      const gchar *module = page->modules[i];

      if (strcmp (module, "sherpa-onnx") == 0
          && voice_installer_has_source (module))
        speech_page_add_installable_list (page, module, "piper",
                                          piper_languages);
      else if (strcmp (module, "audiocpp") == 0)
        {
          if (voice_installer_has_source ("audiocpp:piper"))
            speech_page_add_installable_list (page, module, "piper",
                                              piper_languages);
          if (voice_installer_has_source (module))
            speech_page_add_catalogue (page);
        }
      else if (strcmp (module, "rhvoice") == 0
               && voice_installer_has_source (module))
        speech_page_add_installable_list (page, module, "rhvoice",
                                          rhvoice_languages);
    }
}

/* Whether @module can download a voice of @model for @language */
gboolean
speech_page_module_can_install (SpeechPage  *page,
                                const gchar *module,
                                const gchar *language,
                                const gchar *model)
{
  gchar   *cpu = speechd_module_cpu_variant (module);
  gboolean can = FALSE;
  guint    i;

  for (i = 0; model != NULL && language != NULL
              && i < page->installable->len && !can; i++)
    {
      const Installable *item = g_ptr_array_index (page->installable, i);

      can = strcmp (item->module, cpu != NULL ? cpu : module) == 0
            && strcmp (item->model, model) == 0
            && speech_page_same_language (item->language, language);
    }
  g_free (cpu);
  return can;
}

/* Whether the server told what voices @module has */
static gboolean
speech_page_module_lists_voices (SpeechPage  *page,
                                 const gchar *module)
{
  GPtrArray *languages = g_hash_table_lookup (page->module_languages, module);

  return languages != NULL && languages->len > 0;
}



/* Whether @module has a voice for @language; a module that does not list
 * its voices may have one */
static gboolean
speech_page_module_speaks (SpeechPage  *page,
                           const gchar *module,
                           const gchar *language)
{
  GPtrArray *languages;
  guint      i;

  languages = g_hash_table_lookup (page->module_languages, module);
  if (languages == NULL || languages->len == 0)
    return TRUE;

  for (i = 0; i < languages->len; i++)
    if (speech_page_same_language (g_ptr_array_index (languages, i), language))
      return TRUE;

  return FALSE;
}



gboolean
speech_page_array_has (GPtrArray   *array,
                       const gchar *text)
{
  guint i;

  for (i = 0; i < array->len; i++)
    if (strcmp (g_ptr_array_index (array, i), text) == 0)
      return TRUE;

  return FALSE;
}



/* The socket of the server; a new one means the server was restarted (for
 * example to pick up a newly installed module). Only the default address. */
gboolean
speech_page_server_stat (struct stat *st)
{
  gchar   *path;
  gboolean ok;

  if (g_getenv ("SPEECHD_ADDRESS") != NULL)
    return FALSE;
  path = g_build_filename (g_get_user_runtime_dir (), "speech-dispatcher",
                           "speechd.sock", NULL);
  ok = stat (path, st) == 0;
  g_free (path);
  return ok;
}



/* Asks every module for its voices, to know the languages it speaks. The
 * connection is opened anew afterwards, so it uses the default module again. */
void
speech_page_scan_modules (SpeechPage *page)
{
  guint i;
  guint j;

  g_clear_pointer (&page->modules, g_strfreev);
  g_hash_table_remove_all (page->module_languages);
  g_hash_table_remove_all (page->module_voices);
  g_ptr_array_set_size (page->languages, 0);
  g_ptr_array_set_size (page->installable, 0);

  if (!speech_page_connect (page))
    return;

  {
    struct stat st;

    if (speech_page_server_stat (&st))
      {
        page->server_dev = st.st_dev;
        page->server_ino = st.st_ino;
      }
  }

  page->modules = spd_list_modules (page->connection);

  for (i = 0; page->modules != NULL && page->modules[i] != NULL; i++)
    {
      const gchar *module = page->modules[i];
      GPtrArray   *languages;
      SPDVoice   **voices;
      gchar       *base;

      if (g_strv_contains (hidden_modules, module)
          || spd_set_output_module (page->connection, module) != 0)
        continue;

      voices = spd_list_synthesis_voices (page->connection);
      languages = g_ptr_array_new_with_free_func (g_free);
      for (j = 0; voices != NULL && voices[j] != NULL; j++)
        {
          const gchar *language = voices[j]->language;

          if (language == NULL || *language == '\0'
              || speech_page_array_has (languages, language))
            continue;
          g_ptr_array_add (languages, g_strdup (language));

          /* one entry per language: "ru" for "ru", "ru-RU" and "ru_RU";
           * the voices of a language are matched the same way */
          base = g_ascii_strdown (language, strcspn (language, "-_"));
          if (!speech_page_array_has (page->languages, base))
            g_ptr_array_add (page->languages, base);
          else
            g_free (base);
        }
      /* kept for the synthesizer list: the models of all modules */
      if (voices != NULL)
        g_hash_table_insert (page->module_voices, g_strdup (module), voices);

      g_hash_table_insert (page->module_languages, g_strdup (module),
                           languages);
    }

  speech_page_scan_installable (page);
  g_ptr_array_sort (page->languages, speech_page_compare_strings);

  spd_close (page->connection);
  page->connection = NULL;
  speech_page_connect (page);
}



/* Writes @module ("" for none) as the synthesizer of the selected language:
 * its LanguageDefaultModule line, and DefaultModule when it is the default
 * language (texts and clients without a language) */
void
speech_page_store_module (SpeechPage  *page,
                          const gchar *module)
{
  gchar *language = speech_page_get_language (page);
  gchar *default_language = speechd_config_get (page->config, "DefaultLanguage");

  if (language == NULL || *language == '\0'
      || speech_page_same_language (language, default_language != NULL
                                               ? default_language
                                               : DEFAULT_LANGUAGE))
    {
      if (*module == '\0')
        speechd_config_unset (page->config, "DefaultModule");
      else
        speechd_config_set (page->config, "DefaultModule", module);
    }

  if (language != NULL && *language != '\0')
    speechd_config_set_language_module (page->config, language,
                                        *module != '\0' ? module : NULL);

  g_free (default_language);
  g_free (language);

  speech_page_park_preloads (page);
}



/* Synthesizer, engine, device (user, 2026-11-22): the dialog offers the
 * models first (Piper, Kokoro, RHVoice...), then the module that runs the
 * chosen one, then CPU or graphics card. The configuration is unchanged:
 * speechd keeps a module and a voice per language, the model is read from
 * the voice. */

/* modules that serve several models: a voice name starts with its model,
 * "piper-ru-irina", "supertonic-ru-female-1" (sd_sherpa) */
static const gchar *multi_model_modules[] = { "sherpa-onnx", "audiocpp", NULL };

/* the names of the models, by the first part of their voice names or the
 * module that serves only one */
static const Choice model_names[] =
{
  { "kokoro", "Kokoro" },
  { "mms", "MMS" },
  { "piper", "Piper" },
  { "pocket", "Pocket TTS" },
  { "rhvoice", "RHVoice" },
  { "silero", "Silero" },
  { "supertonic", "Supertonic" },
  { "teratts", "TeraTTS" },
  { "tinyvoca", "tiny-voca-ru" },
  { "vits", "VITS" },
  { "vosk", "Vosk TTS" },
};

/* @module without "-vulkan-rs" */
static gchar *
speech_page_module_base (const gchar *module)
{
  gchar *base = speechd_module_cpu_variant (module);

  return base != NULL ? base : g_strdup (module);
}

/* The model a voice of @module belongs to, as an interned key: "piper" for
 * "piper-ru-irina" of sherpa-onnx, "rhvoice" for every voice of rhvoice */
const gchar *
speech_page_voice_model (const gchar *module,
                         const gchar *voice)
{
  gchar       *base = speech_page_module_base (module);
  const gchar *key;

  if (voice != NULL && g_strv_contains (multi_model_modules, base))
    {
      gchar *family = g_ascii_strdown (voice, strcspn (voice, "-"));

      key = g_intern_string (family);
      g_free (family);
    }
  else
    key = g_intern_string (base);

  g_free (base);
  return key;
}

/* The speaker part of a voice name, for the list under its model:
 * "irina" for "piper-ru-irina", "bf_emma" for "kokoro-en-gb-bf_emma" */
/* Voices named by their kind ("male-1", "female-2", Supertonic) in the
 * user's language; other names are names */
static gchar *
speech_page_translate_voice (const gchar *name)
{
  const gchar *number = NULL;
  gboolean     male = FALSE;

  if (g_str_has_prefix (name, "male-"))
    {
      male = TRUE;
      number = name + 5;
    }
  else if (g_str_has_prefix (name, "female-"))
    {
      male = FALSE;
      number = name + 7;
    }
  if (number == NULL || *number == '\0' || strspn (number, "0123456789") != strlen (number))
    return g_strdup (name);

  /* TRANSLATORS: a voice named by its kind and number: "male 1" */
  return male ? g_strdup_printf (C_("voice name", "male %s"), number)
              : g_strdup_printf (C_("voice name", "female %s"), number);
}



static gchar *
speech_page_voice_label (const gchar *module,
                         SPDVoice    *voice)
{
  const gchar *model = speech_page_voice_model (module, voice->name);
  const gchar *language = voice->language != NULL ? voice->language : "";
  const gchar *rest = voice->name;
  gsize        len = strlen (model);
  gsize        k;

  if (g_ascii_strncasecmp (rest, model, len) != 0 || rest[len] != '-')
    return speech_page_translate_voice (voice->name);
  rest += len + 1;

  /* the language, "en-gb" for "en-GB" */
  for (k = 0; language[k] != '\0' && rest[k] != '\0'; k++)
    if (g_ascii_tolower (rest[k]) != g_ascii_tolower (language[k])
        && !(strchr ("-_", rest[k]) != NULL && strchr ("-_", language[k]) != NULL))
      break;
  if (k > 0 && language[k] == '\0' && rest[k] == '-')
    rest += k + 1;

  /* "mms-ru": nothing but the model and the language */
  if (*rest == '\0' || g_ascii_strcasecmp (rest, language) == 0)
    rest = voice->name;

  return speech_page_translate_voice (rest);
}

static const gchar *
speech_page_model_name (const gchar *model)
{
  guint i;

  for (i = 0; i < G_N_ELEMENTS (model_names); i++)
    if (strcmp (model_names[i].id, model) == 0)
      return model_names[i].label;

  return model;
}

/* The name of @module in the engine list */
/* the modules of linux-tts that run their synthesizer with ONNX Runtime */
static const gchar *const onnx_modules[] = {
  "kokoro", "silero", "teratts", "vosk", NULL
};

static gchar *
speech_page_engine_name (const gchar *module)
{
  gchar       *base = speech_page_module_base (module);
  gchar       *cpu = speechd_module_cpu_variant (module);
  /* the graphics card variant runs on the same runtime, with Vulkan */
  const gchar *vulkan = cpu != NULL ? ", Vulkan" : "";
  gchar       *name;

  if (strcmp (base, "sherpa-onnx") == 0)
    name = g_strdup_printf ("sherpa-onnx (ONNX%s)", vulkan);
  else if (strcmp (base, "audiocpp") == 0)
    name = g_strdup_printf ("audio.cpp (ggml%s)", vulkan);
  else if (g_strv_contains (onnx_modules, base))
    name = g_strdup_printf ("%s (ONNX%s)", base, vulkan);
  else if (cpu != NULL)
    name = g_strdup_printf ("%s (Vulkan)", base);
  else
    name = g_strdup (base);
  g_free (cpu);

  g_free (base);
  return name;
}

/* Whether @module is an entry of the lists: not hidden, and not the
 * graphics card variant of a module the server has (the device list picks
 * that one) */
static gboolean
speech_page_module_listed (SpeechPage  *page,
                           const gchar *module)
{
  gchar   *cpu;
  gboolean listed;

  if (g_strv_contains (hidden_modules, module))
    return FALSE;
  cpu = speechd_module_cpu_variant (module);
  listed = cpu == NULL || page->modules == NULL
           || !g_strv_contains ((const gchar *const *) page->modules, cpu);
  g_free (cpu);
  return listed;
}

/* Adds the models @module has for @language to @models (interned keys);
 * a module that lists no voices stands for one model */
static void
speech_page_module_models (SpeechPage  *page,
                           const gchar *module,
                           const gchar *language,
                           GPtrArray   *models)
{
  SPDVoice **voices = g_hash_table_lookup (page->module_voices, module);
  gboolean   any = FALSE;
  guint      i;

  if (!speech_page_module_speaks (page, module, language))
    return;
  for (i = 0; voices != NULL && voices[i] != NULL; i++)
    {
      const gchar *key;

      if (voices[i]->name == NULL || voices[i]->language == NULL
          || !speech_page_same_language (voices[i]->language, language))
        continue;
      any = TRUE;
      key = speech_page_voice_model (module, voices[i]->name);
      if (!g_ptr_array_find (models, key, NULL))
        g_ptr_array_add (models, (gpointer) key);
    }
  if (!any)
    {
      const gchar *key = speech_page_voice_model (module, NULL);

      if (!g_ptr_array_find (models, key, NULL))
        g_ptr_array_add (models, (gpointer) key);
    }
}

/* Whether @module has an installed voice of @model (NULL: any) for
 * @language */
static gboolean
speech_page_module_has_voice (SpeechPage  *page,
                              const gchar *module,
                              const gchar *language,
                              const gchar *model)
{
  GPtrArray *models;
  gboolean   has;

  if (model == NULL)
    return speech_page_module_speaks (page, module, language);
  models = g_ptr_array_new ();
  speech_page_module_models (page, module, language, models);
  has = g_ptr_array_find (models, g_intern_string (model), NULL);
  g_ptr_array_free (models, TRUE);
  return has;
}

/* Whether any module has an installed voice of @model for @language */
gboolean
speech_page_model_installed (SpeechPage  *page,
                             const gchar *language,
                             const gchar *model)
{
  guint i;

  for (i = 0; page->modules != NULL && page->modules[i] != NULL; i++)
    if (!g_strv_contains (hidden_modules, page->modules[i])
        && speech_page_module_has_voice (page, page->modules[i], language, model))
      return TRUE;
  return FALSE;
}

/* Whether @module is for @model and @language: with a voice, or with one
 * to download */
static gboolean
speech_page_module_has_model (SpeechPage  *page,
                              const gchar *module,
                              const gchar *language,
                              const gchar *model)
{
  return speech_page_module_has_voice (page, module, language, model)
         || speech_page_module_can_install (page, module, language, model);
}

/* The model the configured module speaks @language with: the model of its
 * configured voice, else of the voice the voice type selects */
static const gchar *
speech_page_configured_model (SpeechPage  *page,
                              const gchar *module,
                              const gchar *language)
{
  SPDVoice   **voices;
  const gchar *voice_language = NULL;
  const gchar *key = NULL;
  gchar       *active = NULL;
  gchar       *type;
  guint        i;

  if (module == NULL || *module == '\0'
      || !speech_page_module_speaks (page, module, language))
    return NULL;
  voices = g_hash_table_lookup (page->module_voices, module);
  if (voices == NULL)
    return speech_page_voice_model (module, NULL);

  for (i = 0; voices[i] != NULL; i++)
    if (voices[i]->language != NULL
        && speech_page_same_language (voices[i]->language, language)
        && (voice_language == NULL
            || g_ascii_strcasecmp (voices[i]->language, language) == 0))
      voice_language = voices[i]->language;
  type = speech_page_get_voice_type (page);
  if (voice_language != NULL)
    active = speechd_module_get_voice (module, voice_language, type);
  for (i = 0; active != NULL && voices[i] != NULL; i++)
    if (g_strcmp0 (voices[i]->name, active) == 0)
      key = speech_page_voice_model (module, active);
  if (key == NULL)
    {
      const gchar *name = speech_page_resolve_voice (voices, language, type);

      if (name != NULL)
        key = speech_page_voice_model (module, name);
    }
  g_free (active);
  g_free (type);
  return key;
}

/* The models in the list, the lightest first (user, 2026-11-26: CPU time and
 * memory of the measurements in RESEARCH-tts-engines.md); the ones not named
 * here follow, by name */
static const gchar *model_weight_order[] =
{
  "rhvoice", "tinyvoca", "silero", "piper", "vosk", "supertonic", "teratts", "pocket",
  "kokoro", "vits", NULL
};

static guint
speech_page_model_rank (const gchar *key)
{
  guint i;

  for (i = 0; model_weight_order[i] != NULL; i++)
    if (strcmp (model_weight_order[i], key) == 0)
      return i;
  return i;
}

static gint
speech_page_compare_models (gconstpointer a,
                            gconstpointer b)
{
  const gchar *x = *(const gchar **) a;
  const gchar *y = *(const gchar **) b;
  guint        rx = speech_page_model_rank (x);
  guint        ry = speech_page_model_rank (y);

  if (rx != ry)
    return rx < ry ? -1 : 1;
  return g_utf8_collate (speech_page_model_name (x), speech_page_model_name (y));
}

/* Offers the models of all modules for the selected language and selects
 * the one chosen in this run, else the one the configuration speaks with */
void
speech_page_fill_models (SpeechPage *page)
{
  GtkComboBoxText *combo;
  GPtrArray       *models;
  const gchar     *selected = NULL;
  const gchar     *first = NULL;
  gchar           *language;
  gchar           *current = NULL;
  gboolean         updating = page->updating;
  guint            i;

  if (page->model_combo == NULL)
    return;
  combo = GTK_COMBO_BOX_TEXT (page->model_combo);
  language = speech_page_get_language (page);
  current = speechd_config_get_language_module (page->config, language);
  if (current == NULL)
    current = speechd_config_get (page->config, "DefaultModule");

  models = g_ptr_array_new ();
  for (i = 0; page->modules != NULL && page->modules[i] != NULL; i++)
    {
      guint before = models->len;

      if (!speech_page_module_listed (page, page->modules[i]))
        continue;
      speech_page_module_models (page, page->modules[i], language, models);
      /* sherpa-onnx first, as in the engine list; a module that lists no
       * voices is not taken before a voice to download */
      if (models->len > before
          && speech_page_module_lists_voices (page, page->modules[i])
          && (first == NULL || strcmp (page->modules[i], "sherpa-onnx") == 0))
        first = page->modules[i];
    }

  /* the models with a voice to download only, after the installed ones:
   * the fallback below takes the first */
  for (i = 0; i < page->installable->len; i++)
    {
      const Installable *item = g_ptr_array_index (page->installable, i);

      if (speech_page_same_language (item->language, language)
          && !g_ptr_array_find (models, item->model, NULL))
        g_ptr_array_add (models, (gpointer) item->model);
    }

  if (page->model != NULL
      && g_ptr_array_find (models, g_intern_string (page->model), NULL))
    selected = g_intern_string (page->model);
  if (selected == NULL)
    {
      selected = speech_page_configured_model (page, current, language);
      if (selected != NULL && !g_ptr_array_find (models, selected, NULL))
        selected = NULL;
    }
  /* nothing configured: the model of the voice the first module would
   * choose by the voice type */
  if (selected == NULL && first != NULL)
    selected = speech_page_configured_model (page, first, language);
  for (i = 0; selected == NULL && first == NULL
              && i < page->installable->len; i++)
    {
      const Installable *item = g_ptr_array_index (page->installable, i);

      if (speech_page_same_language (item->language, language))
        selected = item->model;
    }
  if (selected == NULL && models->len > 0)
    selected = g_ptr_array_index (models, 0);

  /* MMS is offered in More Models only; shown here only while it is the
   * model in use or the language has no other */
  if (g_strcmp0 (selected, "mms") != 0 && models->len > 1)
    g_ptr_array_remove (models, (gpointer) g_intern_string ("mms"));
  if (selected != NULL && !g_ptr_array_find (models, selected, NULL))
    selected = models->len > 0 ? g_ptr_array_index (models, 0) : NULL;

  g_ptr_array_sort (models, speech_page_compare_models);
  page->updating = TRUE;
  gtk_combo_box_text_remove_all (combo);
  for (i = 0; i < models->len; i++)
    {
      const gchar *key = g_ptr_array_index (models, i);

      gtk_combo_box_text_append (combo, key, speech_page_model_name (key));
    }
  if (selected != NULL)
    gtk_combo_box_set_active_id (GTK_COMBO_BOX (combo), selected);
  if (voice_installer_has_source ("audiocpp"))
    gtk_combo_box_text_append (combo, SPEECH_PAGE_MORE_MODELS_ID,
                               _("More Synthesizers…"));
  gtk_widget_set_sensitive (page->model_combo,
                            models->len > 0
                            || voice_installer_has_source ("audiocpp"));
  page->updating = updating;

  g_ptr_array_free (models, TRUE);
  g_free (current);
  g_free (language);
}

/* The selected model, or NULL while there is none */
const gchar *
speech_page_get_model (SpeechPage *page)
{
  if (page->model_combo == NULL)
    return NULL;
  return gtk_combo_box_get_active_id (GTK_COMBO_BOX (page->model_combo));
}

/* After the model, the engine or the device changed: the module may have no
 * voice configured for the language, or one of another model. Take @prefer,
 * the voice used before, when the list has it (the same voice on the
 * graphics card), else the first voice of the list, and save it. */
gboolean
speech_page_ensure_voice (SpeechPage  *page,
                          const gchar *prefer)
{
  GtkComboBox *combo = GTK_COMBO_BOX (page->voice_combo);

  if (page->updating || !gtk_widget_get_sensitive (page->voice_combo)
      || gtk_combo_box_get_active_id (combo) != NULL)
    return FALSE;
  if (prefer != NULL && strcmp (prefer, SPEECH_PAGE_ADD_VOICES_ID) == 0)
    prefer = NULL;
  /* a model with a favourite voice (the list is sorted by name, and the
   * first would be another one) */
  if (prefer == NULL)
    {
      const gchar *model = speech_page_get_model (page);
      gchar       *language = speech_page_get_language (page);

      if (model != NULL && language != NULL && strcmp (model, "teratts") == 0
          && (strcmp (language, "ru") == 0 || g_str_has_prefix (language, "ru-")))
        {
          gchar *fav = g_strdup_printf ("%s-ru-m5", model);

          if (gtk_combo_box_set_active_id (combo, fav))
            {
              g_free (fav);
              g_free (language);
              return TRUE;
            }
          g_free (fav);
        }
      g_free (language);
    }
  /* emits "changed": the voice is saved */
  if (prefer == NULL || !gtk_combo_box_set_active_id (combo, prefer))
    {
      /* Look at the first entry with "changed" ignored: when it is "Add
       * voices…" (no voice of this model for the language), selecting it
       * would open the download window by itself. */
      page->updating = TRUE;
      gtk_combo_box_set_active (combo, 0);
      if (g_strcmp0 (gtk_combo_box_get_active_id (combo),
                     SPEECH_PAGE_ADD_VOICES_ID) == 0)
        {
          /* only "Add voices…" in the list: no voice to take */
          gtk_combo_box_set_active (combo, -1);
          page->updating = FALSE;
          return FALSE;
        }
      gtk_combo_box_set_active (combo, -1);
      page->updating = FALSE;
      gtk_combo_box_set_active (combo, 0);
    }
  return gtk_combo_box_get_active_id (combo) != NULL;
}



/* Offers the modules ("engines") that run the selected model for the
 * selected language, and selects the configured one */
void
speech_page_fill_modules (SpeechPage *page)
{
  GtkComboBoxText *combo = GTK_COMBO_BOX_TEXT (page->module_combo);
  const gchar     *model = speech_page_get_model (page);
  const gchar     *first = NULL;
  const gchar     *offer = NULL;
  gboolean         chosen;
  gchar           *current = NULL;
  gchar           *language;
  gboolean         found = FALSE;
  guint            n = 0;
  guint            i;

  language = speech_page_get_language (page);
  if (language != NULL && *language != '\0')
    current = speechd_config_get_language_module (page->config, language);
  chosen = current != NULL;
  if (current == NULL)
    current = speechd_config_get (page->config, "DefaultModule");

  /* sherpa-onnx, the module of the linux-tts-* packages, before the
   * others, which are heavier or need their model installed by hand */
  for (i = 0; page->modules != NULL && page->modules[i] != NULL; i++)
    if (speech_page_module_listed (page, page->modules[i])
        && speech_page_module_has_voice (page, page->modules[i], language, model)
        && (first == NULL || strcmp (page->modules[i], "sherpa-onnx") == 0))
      first = page->modules[i];

  /* Without a module for the language Speech Dispatcher would use
   * espeak-ng, which is hidden here, or a module without a voice for it,
   * which reads the text with a voice of another language; a module
   * without the chosen model would not speak with it. Take the first one
   * that does instead, also in the configuration, so the dialog shows
   * what is used. The graphics card stays in use when that one has a
   * variant for it. */
  if (first != NULL
      && (current == NULL || *current == '\0'
          || !speech_page_module_has_voice (page, current, language, model)))
    {
      gchar *gpu = NULL;

      if (current != NULL && g_str_has_suffix (current, "-vulkan-rs"))
        gpu = speech_page_gpu_twin (page, first);
      if (gpu != NULL && !speech_page_module_speaks (page, gpu, language))
        g_clear_pointer (&gpu, g_free);
      g_free (current);
      current = speech_page_default_device (page, gpu != NULL ? gpu : first,
                                            language, model);
      g_free (gpu);
      speech_page_store_module (page, current);
      if (speechd_config_is_dirty (page->config))
        speech_page_queue_save (page);
    }

  /* No voice of the model anywhere: show a module that can download one,
   * but keep the configuration until there is a voice. audio.cpp before
   * sherpa-onnx. */
  else if (first == NULL
           && (current == NULL || !chosen
               || !speech_page_module_has_model (page, current, language, model)))
    {
      for (i = 0; page->modules != NULL && page->modules[i] != NULL; i++)
        if (speech_page_module_listed (page, page->modules[i])
            && speech_page_module_can_install (page, page->modules[i],
                                               language, model)
            && (offer == NULL || strcmp (page->modules[i], "audiocpp") == 0))
          offer = page->modules[i];
      if (offer != NULL)
        {
          gchar *gpu = NULL;

          if (current != NULL && g_str_has_suffix (current, "-vulkan-rs"))
            gpu = speech_page_gpu_twin (page, offer);
          g_free (current);
          current = speech_page_default_device (page, gpu != NULL ? gpu : offer,
                                                language, model);
          g_free (gpu);
        }
    }

  /* the user chose this synthesizer: its device, also when the module
   * stays */
  else if (page->prefer_device && current != NULL && *current != '\0')
    {
      gchar *wanted = speech_page_default_device (page, current, language,
                                                  model);

      if (strcmp (wanted, current) != 0)
        {
          g_free (current);
          current = wanted;
          if (speech_page_module_has_voice (page, current, language, model))
            {
              speech_page_store_module (page, current);
              if (speechd_config_is_dirty (page->config))
                speech_page_queue_save (page);
            }
        }
      else
        g_free (wanted);
    }

  gtk_combo_box_text_remove_all (combo);
  for (i = 0; page->modules != NULL && page->modules[i] != NULL; i++)
    {
      const gchar *module = page->modules[i];
      gchar       *gpu;
      gchar       *label;
      gboolean     runs;

      /* a graphics card variant is no entry of its own: the device list
       * picks it, and the entry of its module stands for it */
      if (!speech_page_module_listed (page, module))
        continue;
      gpu = speech_page_gpu_twin (page, module);
      if (gpu != NULL && g_strcmp0 (gpu, current) == 0)
        module = gpu;
      runs = speech_page_module_has_model (page, module, language, model);
      /* the configured module without a voice stays when nothing speaks */
      if (g_strcmp0 (module, current) == 0)
        found = TRUE;
      else if (!runs)
        {
          g_free (gpu);
          continue;
        }

      label = speech_page_engine_name (module);
      if (!runs)
        {
          gchar *text;

          /* TRANSLATORS: a synthesizer without a voice for the language */
          text = g_strdup_printf (_("%s (no voice)"), label);
          g_free (label);
          label = text;
        }
      gtk_combo_box_text_append (combo, module, label);
      g_free (label);
      g_free (gpu);
      n++;
    }

  /* keep a configured module that is not loaded at the moment */
  if (current != NULL && *current != '\0' && !found)
    {
      gtk_combo_box_text_append (combo, current, current);
      n++;
    }

  if (current != NULL)
    gtk_combo_box_set_active_id (GTK_COMBO_BOX (combo), current);

  /* the engine is shown even without a choice: what runs the model
   * (ONNX, ggml) matters to people who know them */
  if (page->module_label != NULL)
    {
      gtk_widget_set_visible (page->module_label, n > 0);
      gtk_widget_set_visible (page->module_combo, n > 0);
      gtk_widget_set_sensitive (page->module_combo, n > 1);
    }

  g_free (language);
  g_free (current);
}



static gint
speech_page_compare_strings (gconstpointer a,
                             gconstpointer b)
{
  return g_strcmp0 (*(const gchar **) a, *(const gchar **) b);
}



/* The name shown for a language code, in the language of the session:
 * "Deutsch" for "de"; the code itself when iso-codes does not know it */
static gchar *
speech_page_language_label (const gchar *code)
{
  return lang_names_label (code, NULL, code);
}



static gint
speech_page_compare_labels (gconstpointer a,
                            gconstpointer b,
                            gpointer      labels)
{
  return g_utf8_collate (g_hash_table_lookup (labels, *(const gchar **) a),
                         g_hash_table_lookup (labels, *(const gchar **) b));
}



/* Offers the languages of all modules by name, sorted by name; the codes
 * are the ids */
void
speech_page_fill_languages (SpeechPage *page)
{
  GtkComboBoxText *combo = GTK_COMBO_BOX_TEXT (page->language_combo);
  GHashTable      *labels;
  GPtrArray       *codes;
  guint            i;

  labels = g_hash_table_new_full (g_str_hash, g_str_equal, NULL, g_free);
  codes = g_ptr_array_new ();
  for (i = 0; i < page->languages->len; i++)
    {
      const gchar *code = g_ptr_array_index (page->languages, i);

      g_hash_table_insert (labels, (gpointer) code,
                           speech_page_language_label (code));
      g_ptr_array_add (codes, (gpointer) code);
    }
  g_ptr_array_sort_with_data (codes, speech_page_compare_labels, labels);

  gtk_combo_box_text_remove_all (combo);
  for (i = 0; i < codes->len; i++)
    gtk_combo_box_text_append (combo, g_ptr_array_index (codes, i),
                               g_hash_table_lookup (labels,
                                                    g_ptr_array_index (codes, i)));
  g_ptr_array_free (codes, TRUE);
  g_hash_table_destroy (labels);
}



/* Shows the language of a code in the entry: its name, or the code when
 * the name is not known (or the code is not one) */
void
speech_page_set_language_text (SpeechPage  *page,
                               const gchar *code)
{
  GtkWidget *entry = gtk_bin_get_child (GTK_BIN (page->language_combo));
  gchar     *label = NULL;

  if (code != NULL && *code != '\0' && speech_page_is_language_code (code))
    label = speech_page_language_label (code);
  gtk_entry_set_text (GTK_ENTRY (entry),
                      label != NULL ? label : (code != NULL ? code : ""));
  g_free (label);
}



/* The code of the language in the entry, "" for an empty one: the chosen
 * item, a typed name of a listed language ("deutsch", any case), else the
 * typed text, a code like "pt-BR" (or a mistyped one) */
gchar *
speech_page_entry_language (SpeechPage *page)
{
  GtkWidget   *entry = gtk_bin_get_child (GTK_BIN (page->language_combo));
  const gchar *id = gtk_combo_box_get_active_id (GTK_COMBO_BOX (page->language_combo));
  gchar       *text;
  gchar       *folded;
  guint        i;

  if (id != NULL)
    return g_strdup (id);

  text = g_strstrip (g_strdup (gtk_entry_get_text (GTK_ENTRY (entry))));
  if (*text == '\0')
    return text;
  folded = g_utf8_casefold (text, -1);
  for (i = 0; i < page->languages->len; i++)
    {
      const gchar *code = g_ptr_array_index (page->languages, i);
      gchar       *label = speech_page_language_label (code);
      gchar       *label_folded = g_utf8_casefold (label, -1);
      gboolean     same = g_strcmp0 (folded, label_folded) == 0;

      g_free (label_folded);
      g_free (label);
      if (same)
        {
          g_free (folded);
          g_free (text);
          return g_strdup (code);
        }
    }
  g_free (folded);
  return text;
}



/* Asks the selected module for its voices */
void
speech_page_load_voices (SpeechPage *page)
{
  const gchar *module;

  if (page->voices != NULL)
    free_spd_voices (page->voices);
  page->voices = NULL;

  if (page->connection == NULL)
    return;

  module = gtk_combo_box_get_active_id (GTK_COMBO_BOX (page->module_combo));
  if (module != NULL && *module != '\0')
    spd_set_output_module (page->connection, module);

  page->voices = spd_list_synthesis_voices (page->connection);
}


/* No voices from the selected module: it is most likely still starting after
 * a reload (ours or anyone's). Read everything again in a moment, as the
 * module list and languages came from the same half-started server. */
void
speech_page_retry_if_empty (SpeechPage *page)
{
  if (page->connection == NULL
      || (page->voices != NULL && page->voices[0] != NULL))
    {
      page->refill_tries = 0;
      return;
    }
  if (page->refill_id != 0 || page->refill_tries >= RETRY_MAX)
    return;
  page->refill_tries++;
  page->refill_id = g_timeout_add (RETRY_DELAY_MS,
                                   speech_page_refill_modules, page);
}



static gboolean
speech_page_same_language (const gchar *a,
                           const gchar *b)
{
  gsize len = strcspn (a, "-_");

  return len == strcspn (b, "-_") && g_ascii_strncasecmp (a, b, len) == 0;
}



/* The voice of @voices that a voice type like "FEMALE2" selects for
 * @language, or NULL when the module does not tell.  Modules report either
 * the gender ("male"/"female", sd_zonos3: the n-th voice of that gender,
 * else the n-th voice) or the voice type a voice serves (the generic
 * modules' AddVoice: that type, else MALE1, else the first voice). */
static const gchar *
speech_page_resolve_voice (SPDVoice   **voices,
                           const gchar *language,
                           const gchar *type)
{
  GPtrArray   *candidates;
  const gchar *gender = NULL;
  const gchar *rest = type;
  const gchar *found = NULL;
  gboolean     by_gender = FALSE;
  gboolean     by_type = FALSE;
  guint        index = 0;
  guint        i, t;

  if (voices == NULL)
    return NULL;

  candidates = g_ptr_array_new ();
  for (i = 0; voices[i] != NULL; i++)
    {
      const gchar *variant = voices[i]->variant;

      if (voices[i]->language == NULL
          || !speech_page_same_language (voices[i]->language, language))
        continue;
      g_ptr_array_add (candidates, voices[i]);
      if (variant == NULL)
        continue;
      if (g_ascii_strcasecmp (variant, "male") == 0
          || g_ascii_strcasecmp (variant, "female") == 0)
        by_gender = TRUE;
      for (t = 0; t < G_N_ELEMENTS (speech_page_voice_types); t++)
        if (g_ascii_strcasecmp (variant, speech_page_voice_types[t].id) == 0)
          by_type = TRUE;
    }

  if (g_ascii_strncasecmp (rest, "CHILD_", 6) == 0)
    rest += 6;
  if (g_ascii_strncasecmp (rest, "FEMALE", 6) == 0)
    gender = "female", rest += 6;
  else if (g_ascii_strncasecmp (rest, "MALE", 4) == 0)
    gender = "male", rest += 4;
  if (g_ascii_isdigit (*rest) && atoi (rest) > 0)
    index = atoi (rest) - 1;

  /* sd_zonos3 without genders: the n-th voice of the language */
  if (candidates->len > 0 && !by_gender && !by_type)
    found = ((SPDVoice *) g_ptr_array_index (candidates,
                                             index % candidates->len))->name;
  else if (candidates->len > 0 && by_gender)
    {
      GPtrArray *same = g_ptr_array_new ();

      for (i = 0; i < candidates->len; i++)
        {
          SPDVoice *voice = g_ptr_array_index (candidates, i);

          if (voice->variant != NULL && gender != NULL
              && g_ascii_strcasecmp (voice->variant, gender) == 0)
            g_ptr_array_add (same, voice);
        }
      if (same->len == 0)
        g_ptr_array_extend (same, candidates, NULL, NULL);
      found = ((SPDVoice *) g_ptr_array_index (same, index % same->len))->name;
      g_ptr_array_free (same, TRUE);
    }
  else if (candidates->len > 0 && by_type)
    {
      const gchar *tries[] = { type, "MALE1" };

      for (t = 0; t < G_N_ELEMENTS (tries) && found == NULL; t++)
        for (i = 0; i < candidates->len && found == NULL; i++)
          {
            SPDVoice *voice = g_ptr_array_index (candidates, i);

            if (voice->variant != NULL
                && g_ascii_strcasecmp (voice->variant, tries[t]) == 0)
              found = voice->name;
          }
      if (found == NULL)
        found = ((SPDVoice *) g_ptr_array_index (candidates, 0))->name;
    }

  g_ptr_array_free (candidates, TRUE);

  return found;
}



/* The graphics card variant of @module when the server has it, else NULL */
gchar *
speech_page_gpu_twin (SpeechPage  *page,
                      const gchar *module)
{
  gchar *gpu = speechd_module_gpu_variant (module);

  if (gpu != NULL && page->modules != NULL
      && g_strv_contains ((const gchar *const *) page->modules, gpu))
    return gpu;

  g_free (gpu);
  return NULL;
}

/* Whether the computer has a graphics card a Vulkan driver may run on: a
 * render node, or the device of the NVIDIA driver. Asking Vulkan itself
 * would load every driver into the dialog; a card without Vulkan makes the
 * variant fail to load, which the dialog shows. */
static gboolean
speech_page_has_gpu (void)
{
  static gint  cached = -1;
  GDir        *dir;
  const gchar *name;

  if (cached >= 0)
    return cached;
  cached = g_file_test ("/dev/nvidia0", G_FILE_TEST_EXISTS);
  dir = g_dir_open ("/dev/dri", 0, NULL);
  while (!cached && dir != NULL && (name = g_dir_read_name (dir)) != NULL)
    cached = g_str_has_prefix (name, "renderD");
  if (dir != NULL)
    g_dir_close (dir);
  if (g_getenv ("SPEECH_SETTINGS_FAKE_GPU") != NULL)
    cached = TRUE;

  return cached;
}

/* Whether the card is used without being asked: not with nouveau, whose
 * Vulkan driver is slower than the processor on the old cards it serves
 * (SPEECH_SETTINGS_FAKE_GPU=nouveau for tests) */
static gboolean
speech_page_gpu_by_default (void)
{
  const gchar *fake = g_getenv ("SPEECH_SETTINGS_FAKE_GPU");
  GDir        *dir;
  const gchar *name;
  gboolean     found = FALSE;

  if (fake != NULL)
    return strcmp (fake, "nouveau") != 0;
  if (g_file_test ("/dev/nvidia0", G_FILE_TEST_EXISTS))
    return TRUE;
  dir = g_dir_open ("/dev/dri", 0, NULL);
  while (!found && dir != NULL && (name = g_dir_read_name (dir)) != NULL)
    if (g_str_has_prefix (name, "renderD"))
      {
        gchar *link = g_build_filename ("/sys/class/drm", name, "device",
                                        "driver", NULL);
        gchar *driver = g_file_read_link (link, NULL);

        found = driver == NULL || !g_str_has_suffix (driver, "/nouveau");
        g_free (driver);
        g_free (link);
      }
  if (dir != NULL)
    g_dir_close (dir);

  return found;
}

/* The synthesizers that stay on the processor, in the dialog's own file:
 * [processor] <synthesizer>=user (switched there) or failed (the card could
 * not load the voice) */
#define DEVICE_FILE  "device.ini"
#define DEVICE_GROUP "processor"

static gchar *
speech_page_device_path (void)
{
  return g_build_filename (g_get_user_config_dir (), "xfce4-speech-settings",
                           DEVICE_FILE, NULL);
}

static gboolean
speech_page_keeps_processor (const gchar *model)
{
  GKeyFile *file = g_key_file_new ();
  gchar    *path = speech_page_device_path ();
  gboolean  keeps;

  keeps = model != NULL
          && g_key_file_load_from_file (file, path, G_KEY_FILE_NONE, NULL)
          && g_key_file_has_key (file, DEVICE_GROUP, model, NULL);
  g_free (path);
  g_key_file_free (file);

  return keeps;
}

/* @why NULL forgets: the graphics card again */
void
speech_page_keep_processor (const gchar *model,
                            const gchar *why)
{
  GKeyFile *file;
  gchar    *path, *dir;

  if (model == NULL)
    return;
  file = g_key_file_new ();
  path = speech_page_device_path ();
  dir = g_path_get_dirname (path);
  g_key_file_load_from_file (file, path, G_KEY_FILE_KEEP_COMMENTS, NULL);
  if (why != NULL)
    g_key_file_set_string (file, DEVICE_GROUP, model, why);
  else
    g_key_file_remove_key (file, DEVICE_GROUP, model, NULL);
  if (g_mkdir_with_parents (dir, 0700) == 0)
    g_key_file_save_to_file (file, path, NULL);
  g_free (dir);
  g_free (path);
  g_key_file_free (file);
}

/* The variant of @module to take when the user chooses a synthesizer: the
 * graphics card one, unless the synthesizer stays on the processor. A
 * variant without the voice is never taken. */
gchar *
speech_page_default_device (SpeechPage  *page,
                            const gchar *module,
                            const gchar *language,
                            const gchar *model)
{
  gchar *base = speechd_module_cpu_variant (module);
  gchar *wanted = NULL;

  if (base == NULL)
    base = g_strdup (module);
  if (speech_page_keeps_processor (model))
    wanted = g_strdup (base);
  else if (speech_page_has_gpu () && speech_page_gpu_by_default ())
    wanted = speech_page_gpu_twin (page, base);

  if (wanted != NULL && g_strcmp0 (wanted, module) != 0
      && !speech_page_module_has_voice (page, wanted, language, model)
      && (speech_page_module_has_voice (page, module, language, model)
          || !speech_page_module_can_install (page, wanted, language, model)))
    g_clear_pointer (&wanted, g_free);
  g_free (base);

  return wanted != NULL ? wanted : g_strdup (module);
}

/* The runtime that runs @module on the graphics card, for the tooltip */
static gchar *
speech_page_gpu_runtime (const gchar *module)
{
  gchar *base = speech_page_module_base (module);
  gchar *name;

  if (strcmp (base, "audiocpp") == 0)
    name = g_strdup ("audio.cpp (ggml), Vulkan");
  else if (strcmp (base, "sherpa-onnx") == 0 || g_strv_contains (onnx_modules, base))
    name = g_strdup ("ONNX Runtime, Vulkan");
  else
    name = g_strdup ("Vulkan");

  g_free (base);
  return name;
}

/* The processor/graphics card switch: on for the graphics card variant,
 * off and greyed when the selected module has none with a voice for the
 * language, or the computer has no graphics card; the tooltip says why, or
 * which runtime runs on the card */
void
speech_page_sync_gpu (SpeechPage *page)
{
  gchar       *module, *cpu, *gpu = NULL, *language, *runtime, *tip;
  const gchar *reason = NULL;
  gboolean     on = FALSE, updating = page->updating;

  if (page->gpu_switch == NULL)
    return;
  module = speech_page_get_module (page);
  cpu = speechd_module_cpu_variant (module);
  language = speech_page_get_language (page);
  if (cpu != NULL && g_strv_contains ((const gchar *const *) page->modules, cpu))
    {
      on = TRUE;
      gpu = g_strdup (module);
    }
  else if ((gpu = speech_page_gpu_twin (page, module)) == NULL)
    reason = _("This synthesizer runs on the processor only.");
  else if (!speech_page_has_gpu ())
    reason = _("No graphics card was found.");
  else if (!speech_page_module_speaks (page, gpu, language))
    reason = _("On the graphics card this synthesizer has no voice for the "
               "language.");

  if (reason != NULL)
    tip = g_strdup (reason);
  else
    {
      runtime = speech_page_gpu_runtime (gpu);
      /* TRANSLATORS: %s is the runtime, as "ONNX Runtime, Vulkan" */
      tip = g_strdup_printf (_("On the graphics card the synthesizer takes "
                               "little processor time, and on most cards it "
                               "speaks faster. The first start after an "
                               "update of the graphics driver takes longer. "
                               "A synthesizer you switch to the processor "
                               "stays there.\n"
                               "Runs with %s."), runtime);
      g_free (runtime);
    }

  page->updating = TRUE;
  gtk_widget_set_visible (page->gpu_box, module != NULL);
  gtk_widget_set_sensitive (page->gpu_box, reason == NULL);
  gtk_widget_set_tooltip_text (page->gpu_box, tip);
  gtk_switch_set_active (GTK_SWITCH (page->gpu_switch), on);
  page->updating = updating;
  g_free (tip);
  g_free (gpu);
  g_free (language);
  g_free (cpu);
  g_free (module);
}



/* The module the dialog configures: the chosen one, else the default */
gchar *
speech_page_get_module (SpeechPage *page)
{
  const gchar *module;

  module = gtk_combo_box_get_active_id (GTK_COMBO_BOX (page->module_combo));
  if (module != NULL && *module != '\0')
    return g_strdup (module);

  return speechd_config_get (page->config, "DefaultModule");
}



gchar *
speech_page_get_language (SpeechPage *page)
{
  gchar *language = speech_page_entry_language (page);

  if (*language == '\0')
    {
      g_free (language);
      language = g_strdup (DEFAULT_LANGUAGE);
    }
  return language;
}



/* The voice type the server asks the modules for */
gchar *
speech_page_get_voice_type (SpeechPage *page)
{
  gchar *type = speechd_config_get (page->config, "DefaultVoiceType");

  if (type == NULL || *type == '\0')
    {
      g_free (type);
      type = g_strdup ("MALE1");
    }

  return type;
}



/* The voice of @name for @language in the module's voice list, or NULL */
SPDVoice *
speech_page_find_voice (SpeechPage  *page,
                        const gchar *name,
                        const gchar *language)
{
  guint i;

  for (i = 0; page->voices != NULL && page->voices[i] != NULL; i++)
    if (g_strcmp0 (page->voices[i]->name, name) == 0
        && page->voices[i]->language != NULL
        && speech_page_same_language (page->voices[i]->language, language))
      return page->voices[i];

  return NULL;
}



/* The widest voice name shown whole, in pixels; a longer one is cut in the
 * middle and its tooltip has all of it */
#define VOICE_NAME_WIDTH 440



static gint
speech_page_text_width (GtkWidget   *widget,
                        const gchar *text)
{
  PangoLayout *layout = gtk_widget_create_pango_layout (widget, text);
  gint         width;

  pango_layout_get_pixel_size (layout, &width, NULL);
  g_object_unref (layout);

  return width;
}



/* a row of the list under the field: the whole name, if it is cut */
static gboolean
speech_page_voice_row_tooltip (GtkWidget  *view,
                               gint        x,
                               gint        y,
                               gboolean    keyboard,
                               GtkTooltip *tooltip,
                               gpointer    data)
{
  GtkTreeModel *model;
  GtkTreePath  *path;
  GtkTreeIter   iter;
  gchar        *text;
  gboolean      cut;

  if (!gtk_tree_view_get_tooltip_context (GTK_TREE_VIEW (view), &x, &y, keyboard,
                                          &model, &path, &iter))
    return FALSE;

  gtk_tree_model_get (model, &iter, 0, &text, -1);
  cut = text != NULL
        && speech_page_text_width (view, text) > VOICE_NAME_WIDTH - 8;
  if (cut)
    {
      gtk_tooltip_set_text (tooltip, text);
      gtk_tree_view_set_tooltip_row (GTK_TREE_VIEW (view), tooltip, path);
    }
  gtk_tree_path_free (path);
  g_free (text);

  return cut;
}



/* The tree view in the popup of a combo box "appears-as-list" is not part
 * of its interface: it is the one that shows the model of the combo box */
typedef struct
{
  GtkTreeModel *model;
  GtkWidget    *view;
} VoiceList;



static void
speech_page_find_voice_list (GtkWidget *widget,
                             gpointer   data)
{
  VoiceList *list = data;

  if (GTK_IS_TREE_VIEW (widget))
    {
      if (gtk_tree_view_get_model (GTK_TREE_VIEW (widget)) == list->model)
        list->view = widget;
    }
  else if (GTK_IS_CONTAINER (widget))
    gtk_container_forall (GTK_CONTAINER (widget), speech_page_find_voice_list,
                          data);
}



static GtkWidget *
speech_page_voice_list (GtkComboBox *combo)
{
  VoiceList  list = { gtk_combo_box_get_model (combo), NULL };
  GList     *windows, *l;

  windows = gtk_window_list_toplevels ();
  for (l = windows; l != NULL; l = l->next)
    speech_page_find_voice_list (l->data, &list);
  g_list_free (windows);

  return list.view;
}



void
speech_page_voice_popup_shown (GtkComboBox *combo)
{
  GtkWidget *view = speech_page_voice_list (combo);

  if (view == NULL
      || g_object_get_data (G_OBJECT (view), "voice-tooltips") != NULL)
    return;
  g_object_set_data (G_OBJECT (view), "voice-tooltips", combo);
  gtk_widget_set_has_tooltip (view, TRUE);
  g_signal_connect (view, "query-tooltip",
                    G_CALLBACK (speech_page_voice_row_tooltip), NULL);
}



/* GTK 3 measures the rows of the list when it is idle.  A list opened
 * between a refill and that moment comes up 2 pixels high and keeps that
 * height, so ask for the rows to be measured again after every refill. */
static gboolean
speech_page_measure_voice_list (gpointer combo)
{
  GtkWidget *view = speech_page_voice_list (combo);

  if (view != NULL)
    gtk_tree_view_columns_autosize (GTK_TREE_VIEW (view));

  return G_SOURCE_REMOVE;
}



/* The list under the field is as wide as the minimum width of its cells:
 * without a width of their own the names there are cut to the width of the
 * field, and "thorsten_emotional-medium-sleepy" looks like "-whisper".  Make
 * the cells as wide as the longest name, up to VOICE_NAME_WIDTH. */
static void
speech_page_fit_voice_names (GtkComboBox *combo)
{
  GtkTreeModel *model = gtk_combo_box_get_model (combo);
  GtkTreeIter   iter;
  GList        *cells, *l;
  gint          width = 0;
  gboolean      valid;

  for (valid = gtk_tree_model_get_iter_first (model, &iter); valid;
       valid = gtk_tree_model_iter_next (model, &iter))
    {
      gchar *text;

      /* column 0 of a GtkComboBoxText is the shown text */
      gtk_tree_model_get (model, &iter, 0, &text, -1);
      width = MAX (width, speech_page_text_width (GTK_WIDGET (combo), text));
      g_free (text);
    }

  cells = gtk_cell_layout_get_cells (GTK_CELL_LAYOUT (combo));
  for (l = cells; l != NULL; l = l->next)
    {
      gint xpad;

      if (!GTK_IS_CELL_RENDERER_TEXT (l->data))
        continue;
      gtk_cell_renderer_get_padding (l->data, &xpad, NULL);
      g_object_set (l->data, "ellipsize", PANGO_ELLIPSIZE_MIDDLE,
                    "max-width-chars", -1,
                    "width", width > 0
                             ? MIN (width + 2 * xpad, VOICE_NAME_WIDTH) : -1,
                    NULL);
    }
  g_list_free (cells);
  gtk_widget_queue_resize (GTK_WIDGET (combo));
}



/* Lists the voices the selected synthesizer has for the selected language
 * and selects the one it speaks with: the voice set in its configuration,
 * else the one the voice type selects. Synthesizers without a voice setting
 * keep the voice type list. */
void
speech_page_update_voices (SpeechPage *page)
{
  GtkComboBoxText    *combo;
  SpeechdVoiceSetting setting;
  GHashTable         *seen;
  const gchar        *model = speech_page_get_model (page);
  gchar              *module;
  gchar              *language;
  gchar              *type;
  gchar              *active = NULL;
  const gchar        *voice_language = NULL;
  gboolean            updating = page->updating;
  gboolean            can_add;
  guint               n = 0;
  guint               i;

  if (page->voice_combo == NULL)
    return;
  combo = GTK_COMBO_BOX_TEXT (page->voice_combo);

  module = speech_page_get_module (page);
  language = speech_page_get_language (page);
  type = speech_page_get_voice_type (page);
  setting = speechd_module_voice_setting (module);

  page->updating = TRUE;
  gtk_combo_box_text_remove_all (combo);

  seen = g_hash_table_new (g_str_hash, g_str_equal);
  for (i = 0; page->voices != NULL && page->voices[i] != NULL; i++)
    {
      SPDVoice *voice = page->voices[i];

      if (voice->name == NULL || voice->language == NULL
          || !speech_page_same_language (voice->language, language)
          || g_hash_table_contains (seen, voice->name))
        continue;
      /* only the voices of the chosen model */
      if (model != NULL
          && speech_page_voice_model (module, voice->name) != g_intern_string (model))
        continue;
      g_hash_table_add (seen, voice->name);
      {
        gchar *label = speech_page_voice_label (module, voice);

        gtk_combo_box_text_append (combo, voice->name, label);
        g_free (label);
      }
      /* an exact match of the language wins, "en" for "en-US" otherwise */
      if (voice_language == NULL
          || g_ascii_strcasecmp (voice->language, language) == 0)
        voice_language = voice->language;
      n++;
    }
  g_hash_table_destroy (seen);
  can_add = speech_page_can_add_voices (page);
  if (can_add)
    gtk_combo_box_text_append (combo, SPEECH_PAGE_ADD_VOICES_ID,
                               _("Add voices…"));

  if (voice_language != NULL)
    active = speechd_module_get_voice (module, voice_language, type);
  /* a configured voice that is gone: the module falls back to the type */
  if (active != NULL && speech_page_find_voice (page, active, language) == NULL)
    g_clear_pointer (&active, g_free);
  if (active == NULL && setting != SPEECHD_VOICE_SETTING_NONE)
    active = g_strdup (speech_page_resolve_voice (page->voices, language,
                                                  type));
  /* a voice of another model is not in the list */
  if (active != NULL && model != NULL
      && speech_page_voice_model (module, active) != g_intern_string (model))
    g_clear_pointer (&active, g_free);
  if (active != NULL)
    gtk_combo_box_set_active_id (GTK_COMBO_BOX (combo), active);

  gtk_widget_set_sensitive (page->voice_combo,
                            (n > 0 || can_add)
                            && setting != SPEECHD_VOICE_SETTING_NONE);
  if (n == 0)
    gtk_widget_set_tooltip_text (page->voice_combo,
                                 _("The synthesizer has no voice for this "
                                   "language"));
  else if (setting == SPEECHD_VOICE_SETTING_NONE)
    gtk_widget_set_tooltip_text (page->voice_combo,
                                 _("This synthesizer chooses its voice by "
                                   "the voice type"));
  else
    gtk_widget_set_tooltip_text (page->voice_combo,
                                 _("The voice for this language, kept in the "
                                   "synthesizer's settings"));

  speech_page_fit_voice_names (GTK_COMBO_BOX (combo));
  g_idle_add_full (G_PRIORITY_LOW, speech_page_measure_voice_list,
                   g_object_ref (combo), g_object_unref);
  {
    gchar *shown = gtk_combo_box_text_get_active_text (combo);

    if (shown != NULL
        && speech_page_text_width (page->voice_combo, shown) > VOICE_NAME_WIDTH - 8)
      gtk_widget_set_tooltip_text (page->voice_combo, shown);
    g_free (shown);
  }

  /* only the synthesizers without a voice setting need the voice type */
  gtk_widget_set_visible (page->voice_type_label,
                          setting == SPEECHD_VOICE_SETTING_NONE);
  gtk_widget_set_visible (page->voice_type_combo,
                          setting == SPEECHD_VOICE_SETTING_NONE);

  page->updating = updating;
  g_free (active);
  g_free (type);
  g_free (language);
  g_free (module);
}



/* TRUE for a language code like "ru", "pt-BR" or "zh_Hant": two or three
 * letters, then parts of letters and digits joined by "-" or "_" */
gboolean
speech_page_is_language_code (const gchar *text)
{
  return g_regex_match_simple ("^[A-Za-z]{2,3}([-_][A-Za-z0-9]{1,8})*$",
                               text, 0, 0);
}



/* The language of the desktop as a speechd code ("ru", "de"), or NULL
 * for C/POSIX */
gchar *
speech_page_locale_language (void)
{
  const gchar * const *names = g_get_language_names ();
  gchar               *code;
  gsize                n;

  if (names == NULL || names[0] == NULL)
    return NULL;
  /* the language alone: clients send "ru" more often than "ru-RU", and
   * a LanguageDefaultModule line for "ru" is found for both */
  n = strcspn (names[0], "_.@");
  code = g_strndup (names[0], n);
  if (g_strcmp0 (code, "C") == 0 || g_strcmp0 (code, "POSIX") == 0 || *code == '\0')
    {
      g_free (code);
      return NULL;
    }
  return code;
}



/* The synthesizer was chosen before it had a voice: once one is there,
 * save the module and take a voice */
static void
speech_page_take_downloaded (SpeechPage *page)
{
  const gchar *model = speech_page_get_model (page);
  gchar       *module = speech_page_get_module (page);
  gchar       *language = speech_page_get_language (page);

  if (page->model != NULL && g_strcmp0 (page->model, model) == 0
      && module != NULL && language != NULL && *language != '\0'
      && gtk_combo_box_get_active_id (GTK_COMBO_BOX (page->voice_combo)) == NULL
      && speech_page_module_has_voice (page, module, language, model))
    {
      speech_page_store_module (page, module);
      speech_page_queue_save (page);
      speech_page_ensure_voice (page, NULL);
    }
  g_free (module);
  g_free (language);
}



/* The modules restart after the reload; ask for the list once they are up. */
gboolean
speech_page_refill_modules (gpointer data)
{
  SpeechPage *page = data;

  page->refill_id = 0;

  if (page->connection != NULL)
    {
      spd_close (page->connection);
      page->connection = NULL;
    }

  page->updating = TRUE;
  speech_page_scan_modules (page);
  speech_page_fill_models (page);
  speech_page_fill_modules (page);
  speech_page_load_voices (page);
  {
    /* the voices of the new connection; refilling must not clear the language */
    gchar *language = speech_page_entry_language (page);

    speech_page_fill_languages (page);
    speech_page_set_language_text (page, language);
    g_free (language);
  }
  page->updating = FALSE;
  speech_page_update_voices (page);
  speech_page_retry_if_empty (page);
  speech_page_take_downloaded (page);

  return G_SOURCE_REMOVE;
}



/* The list of modules is read when the window opens; when the server was
 * restarted meanwhile (a module installed or removed), read it again once the
 * window is used */
/* A module that starts slowly (sherpa-onnx-vulkan-rs sets up the GPU) joins
 * the server's list after the others; a scan made in between, after a
 * reload or a package update, misses it. The list costs one short request:
 * compare it every few seconds and read everything again when it changed,
 * not while the synthesizer list is open. */
gboolean
speech_page_watch_modules (gpointer data)
{
  SpeechPage *page = data;
  gboolean    shown = FALSE;
  gchar     **modules;
  guint       i;

  if (page->connection == NULL || page->refill_id != 0 || page->updating)
    return G_SOURCE_CONTINUE;

  g_object_get (page->module_combo, "popup-shown", &shown, NULL);
  if (!shown && page->model_combo != NULL)
    g_object_get (page->model_combo, "popup-shown", &shown, NULL);
  if (shown)
    return G_SOURCE_CONTINUE;

  modules = spd_list_modules (page->connection);
  if (modules == NULL)
    return G_SOURCE_CONTINUE;

  for (i = 0; modules[i] != NULL && page->modules != NULL
              && page->modules[i] != NULL; i++)
    if (strcmp (modules[i], page->modules[i]) != 0)
      break;

  if (page->modules == NULL || modules[i] != NULL || page->modules[i] != NULL)
    page->refill_id = g_idle_add (speech_page_refill_modules, page);

  g_strfreev (modules);
  return G_SOURCE_CONTINUE;
}
