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
#include <speech-dispatcher/libspeechd.h>

#include "lang-names.h"
#include "speech-page.h"
#include "speech-page-private.h"
#include "voice-installer.h"

#define SAVE_DELAY_MS 400
#define LANGUAGE_DELAY_MS 500
/* time the server needs to restart its modules after a reload */
#define REFILL_DELAY_MS 1500
/* how often the module list is compared with the server's */
#define WATCH_DELAY_MS 2000
/* the test text grows up to this many lines, then scrolls */
#define TEST_MAX_LINES 8


static const Choice punctuation_modes[] =
{
  { "none", N_("None") },
  { "some", N_("Some") },
  { "most", N_("Most") },
  { "all", N_("All") },
};

static const SPDPunctuation punctuation_values[] =
{
  SPD_PUNCT_NONE, SPD_PUNCT_SOME, SPD_PUNCT_MOST, SPD_PUNCT_ALL,
};

static const Choice capital_modes[] =
{
  { "none", N_("Do nothing") },
  { "spell", N_("Say “capital”") },
  { "icon", N_("Play a sound") },
};

static const SPDCapitalLetters capital_values[] =
{
  SPD_CAP_NONE, SPD_CAP_SPELL, SPD_CAP_ICON,
};

/* an empty id leaves the choice to Speech Dispatcher */
static const Choice audio_methods[] =
{
  { "", N_("Automatic") },
  { "pipewire", "PipeWire" },
  { "pulse", "PulseAudio" },
  { "alsa", "ALSA" },
  { "oss", "OSS" },
  { "nas", "NAS" },
  { "libao", "libao" },
};


/* The test sentence in the language that is spoken, not in the language of
 * the dialog, so these are not translated. */
static const struct
{
  const gchar *language;
  const gchar *text;
}
test_texts[] =
{
  { "ar", "هكذا يتكلم حاسوبك." },
  { "be", "Так гаворыць ваш камп’ютар." },
  { "bg", "Ето как говори вашият компютър." },
  { "ca", "Així parla el vostre ordinador." },
  { "cs", "Takhle mluví váš počítač." },
  { "da", "Sådan taler din computer." },
  { "de", "So spricht Ihr Computer." },
  { "el", "Έτσι μιλάει ο υπολογιστής σας." },
  { "en", "This is how your computer speaks." },
  { "es", "Así habla tu ordenador." },
  { "et", "Nii räägib teie arvuti." },
  { "fi", "Näin tietokoneesi puhuu." },
  { "fr", "Voici comment parle votre ordinateur." },
  { "hi", "आपका कंप्यूटर ऐसे बोलता है।" },
  { "hr", "Ovako govori vaše računalo." },
  { "hu", "Így beszél a számítógéped." },
  { "id", "Beginilah komputer Anda berbicara." },
  { "it", "Così parla il tuo computer." },
  { "ja", "これがあなたのコンピューターの声です。" },
  { "kk", "Компьютеріңіз осылай сөйлейді." },
  { "ko", "컴퓨터가 이렇게 말합니다." },
  { "lt", "Taip kalba jūsų kompiuteris." },
  { "lv", "Tā runā jūsu dators." },
  { "nb", "Slik snakker datamaskinen din." },
  { "nl", "Zo spreekt je computer." },
  { "pl", "Tak mówi twój komputer." },
  { "pt", "É assim que o seu computador fala." },
  { "ro", "Așa vorbește computerul dumneavoastră." },
  { "ru", "Так говорит ваш компьютер." },
  { "sk", "Takto hovorí váš počítač." },
  { "sl", "Tako govori vaš računalnik." },
  { "sr", "Овако говори ваш рачунар." },
  { "sv", "Så här talar din dator." },
  { "tr", "Bilgisayarınız böyle konuşur." },
  { "uk", "Так говорить ваш комп’ютер." },
  { "vi", "Đây là cách máy tính của bạn nói." },
  { "zh", "这就是你的电脑说话的声音。" },
};



void
speech_page_show_message (SpeechPage     *page,
                          GtkMessageType  type,
                          const gchar    *message)
{
  gtk_info_bar_set_message_type (GTK_INFO_BAR (page->info_bar), type);
  gtk_label_set_text (GTK_LABEL (page->info_label), message);
  gtk_widget_show (page->info_bar);
}



static gboolean
speech_page_save (gpointer data)
{
  SpeechPage *page = data;
  GError     *error = NULL;
  gchar      *message;
  gboolean    ok;

  page->save_id = 0;

  if (page->config == NULL)
    return G_SOURCE_REMOVE;
  if (!speechd_config_is_dirty (page->config) && !page->reload_pending)
    return G_SOURCE_REMOVE;

  ok = speechd_config_save (page->config, &error);
  if (ok && page->reload_pending)
    {
      page->reload_pending = FALSE;
      page->server_stale = FALSE;
      ok = speechd_server_reload (&error);
      if (ok && !page->closing && speechd_server_reload_restarts ()
          && page->refill_id == 0)
        /* the connection belongs to the old server: refill reconnects */
        page->refill_id = g_timeout_add (1500, speech_page_refill_modules, page);
    }
  else if (ok)
    page->server_stale = TRUE;

  if (!ok)
    {
      message = g_strdup_printf (_("Failed to apply the settings: %s"),
                                 error->message);
      speech_page_show_message (page, GTK_MESSAGE_ERROR, message);
      g_free (message);
      g_error_free (error);
    }

  return G_SOURCE_REMOVE;
}



/* Saves what is pending and lets the server read what it has not yet; on
 * closing */
static void
speech_page_apply (SpeechPage *page)
{
  if (page->save_id != 0)
    {
      g_source_remove (page->save_id);
      page->save_id = 0;
    }
  speech_page_save (page);
  if (page->server_stale)
    {
      page->server_stale = FALSE;
      speechd_server_reload (NULL);
    }
}



void
speech_page_queue_save (SpeechPage *page)
{
  if (page->save_id != 0)
    g_source_remove (page->save_id);
  page->save_id = g_timeout_add (SAVE_DELAY_MS, speech_page_save, page);
}



static GtkWidget *
speech_page_combo_new (const Choice *choices,
                       guint         n_choices)
{
  GtkWidget *combo;
  guint      i;

  combo = gtk_combo_box_text_new ();
  for (i = 0; i < n_choices; i++)
    gtk_combo_box_text_append (GTK_COMBO_BOX_TEXT (combo), choices[i].id,
                               _(choices[i].label));

  return combo;
}



/* Selects the entry with @value (case-insensitive like Speech Dispatcher),
 * or @fallback when there is none. */
static void
speech_page_combo_select (GtkWidget    *combo,
                          const Choice *choices,
                          guint         n_choices,
                          const gchar  *value,
                          const gchar  *fallback)
{
  guint i;

  for (i = 0; value != NULL && i < n_choices; i++)
    if (g_ascii_strcasecmp (choices[i].id, value) == 0)
      {
        gtk_combo_box_set_active_id (GTK_COMBO_BOX (combo), choices[i].id);
        return;
      }

  gtk_combo_box_set_active_id (GTK_COMBO_BOX (combo), fallback);
}



/* speechd's -100 … +100 shown as a signed percentage: "+20 %" */
static gboolean
speech_page_percent_output (GtkSpinButton *spin,
                            gpointer       user_data)
{
  gint   value = gtk_spin_button_get_value_as_int (spin);
  gchar *text;

  text = g_strdup_printf (value > 0 ? "+%d %%" : "%d %%", value);
  if (g_strcmp0 (text, gtk_entry_get_text (GTK_ENTRY (spin))) != 0)
    gtk_entry_set_text (GTK_ENTRY (spin), text);
  g_free (text);

  return TRUE;
}



static gint
speech_page_percent_input (GtkSpinButton *spin,
                           gdouble       *new_value,
                           gpointer       user_data)
{
  const gchar *text = gtk_entry_get_text (GTK_ENTRY (spin));
  gchar       *end;
  gdouble      value;

  while (g_ascii_isspace (*text) || *text == '+')
    text++;
  value = g_ascii_strtod (text, &end);
  while (g_ascii_isspace (*end) || *end == '%')
    end++;
  if (end == text || *end != '\0')
    return GTK_INPUT_ERROR;

  *new_value = value;
  return TRUE;
}



static GtkWidget *
speech_page_percent_new (gint value)
{
  GtkWidget *spin;

  spin = gtk_spin_button_new_with_range (-100, 100, 5);
  gtk_spin_button_set_digits (GTK_SPIN_BUTTON (spin), 0);
  /* new_with_range makes it numeric, which drops the "%" of the output */
  gtk_spin_button_set_numeric (GTK_SPIN_BUTTON (spin), FALSE);
  gtk_spin_button_set_increments (GTK_SPIN_BUTTON (spin), 5, 20);
  gtk_entry_set_width_chars (GTK_ENTRY (spin), 5);
  gtk_entry_set_max_width_chars (GTK_ENTRY (spin), 5);
  gtk_entry_set_alignment (GTK_ENTRY (spin), 1.0);
  g_signal_connect (spin, "output",
                    G_CALLBACK (speech_page_percent_output), NULL);
  g_signal_connect (spin, "input",
                    G_CALLBACK (speech_page_percent_input), NULL);
  gtk_spin_button_set_value (GTK_SPIN_BUTTON (spin), CLAMP (value, -100, 100));
  /* set_value of the initial 0 emits nothing, so "output" never ran */
  speech_page_percent_output (GTK_SPIN_BUTTON (spin), NULL);

  return spin;
}



/* labels of all frames share one width, so the controls line up */
static GtkSizeGroup *label_size_group = NULL;
/* the combos share one width: the widest one's, not the window's */
static GtkSizeGroup *combo_size_group = NULL;
/* the labels of rate, pitch and volume, so their spins line up */
static GtkSizeGroup *percent_label_size_group = NULL;
/* the "Label: [spin]" rows and the test buttons: one column right of the
 * combos */
static GtkSizeGroup *right_size_group = NULL;

/* A label shown later (the homographs row) can be wider than the others:
 * GTK 3 does not widen the label columns of the other grids by itself, and
 * the label then runs under its list */
void
speech_page_resize_groups (void)
{
  GtkSizeGroup *groups[] = { label_size_group, combo_size_group };
  guint         i;

  for (i = 0; i < G_N_ELEMENTS (groups); i++)
    {
      GSList *l;

      if (groups[i] == NULL)
        continue;
      for (l = gtk_size_group_get_widgets (groups[i]); l != NULL; l = l->next)
        gtk_widget_queue_resize (l->data);
    }
}



/* A list cuts a long entry with "…" at this width instead of stretching */
static void
speech_page_ellipsize_combo (GtkWidget *combo)
{
  GList *cells = gtk_cell_layout_get_cells (GTK_CELL_LAYOUT (combo));
  GList *l;

  for (l = cells; l != NULL; l = l->next)
    if (GTK_IS_CELL_RENDERER_TEXT (l->data))
      g_object_set (l->data, "ellipsize", PANGO_ELLIPSIZE_END,
                    "max-width-chars", 32, NULL);
  g_list_free (cells);
}



static void
speech_page_grid_add_at (GtkWidget   *grid,
                         gint         column,
                         gint         row,
                         const gchar *text,
                         GtkWidget   *widget)
{
  GtkWidget *label;

  label = gtk_label_new_with_mnemonic (text);
  gtk_label_set_xalign (GTK_LABEL (label), 0.0);
  if (column == 0)
    gtk_size_group_add_widget (label_size_group, label);
  else
    gtk_widget_set_margin_start (label, 12);
  gtk_label_set_mnemonic_widget (GTK_LABEL (label), widget);
  gtk_grid_attach (GTK_GRID (grid), label, column, row, 1, 1);

  /* natural width, left-aligned: a full-width combo looks huge */
  gtk_widget_set_halign (widget, GTK_IS_COMBO_BOX (widget)
                                 ? GTK_ALIGN_FILL : GTK_ALIGN_START);
  if (GTK_IS_COMBO_BOX (widget))
    {
      /* the widest entry must not stretch every list: a long name is cut
       * with "…" (user, 2026-11-25: the lists were too wide) */
      speech_page_ellipsize_combo (widget);
      gtk_size_group_add_widget (combo_size_group, widget);
      /* a wider window widens the lists and the test text, not the
       * column to their right (user, 2026-12-24) */
      if (column == 0)
        gtk_widget_set_hexpand (widget, TRUE);
    }
  gtk_grid_attach (GTK_GRID (grid), widget, column + 1, row, 1, 1);
}

static void
speech_page_grid_add (GtkWidget   *grid,
                      gint         row,
                      const gchar *text,
                      GtkWidget   *widget)
{
  speech_page_grid_add_at (grid, 0, row, text, widget);
}



/* "Label: [spin]" in column 2 of a row, right of the combos; the
 * tooltip explains the range, 0 is what the synthesizer does by default,
 * not silence */
static void
speech_page_grid_add_percent (GtkWidget   *grid,
                              gint         row,
                              const gchar *text,
                              GtkWidget   *spin,
                              const gchar *low,
                              const gchar *high)
{
  GtkWidget *hbox;
  GtkWidget *label;
  gchar     *tip;

  hbox = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
  /* a wider gap to the combos than between a label and its widget */
  gtk_widget_set_margin_start (hbox, 12);
  gtk_size_group_add_widget (right_size_group, hbox);
  gtk_grid_attach (GTK_GRID (grid), hbox, 2, row, 1, 1);

  label = gtk_label_new_with_mnemonic (text);
  gtk_label_set_xalign (GTK_LABEL (label), 0.0);
  gtk_label_set_mnemonic_widget (GTK_LABEL (label), spin);
  gtk_size_group_add_widget (percent_label_size_group, label);
  gtk_box_pack_start (GTK_BOX (hbox), label, FALSE, FALSE, 0);
  /* at the right edge, where the test buttons end */
  gtk_box_pack_end (GTK_BOX (hbox), spin, FALSE, FALSE, 0);

  tip = g_strdup_printf ("−100 %%: %s\n0 %%: %s\n+100 %%: %s",
                         low, _("Normal"), high);
  gtk_widget_set_tooltip_text (label, tip);
  gtk_widget_set_tooltip_text (spin, tip);
  g_free (tip);
}



static GtkWidget *
speech_page_frame_new (GtkWidget   *box,
                       const gchar *title)
{
  GtkWidget *frame;
  GtkWidget *grid;

  grid = gtk_grid_new ();
  gtk_grid_set_row_spacing (GTK_GRID (grid), 6);
  gtk_grid_set_column_spacing (GTK_GRID (grid), 12);

#ifdef HAVE_XFCE
  {
    GtkWidget *bin;

    frame = xfce_gtk_frame_box_new (title, &bin);
    gtk_container_add (GTK_CONTAINER (bin), grid);
  }
#else
  {
    /* what xfce_gtk_frame_box_new() draws: a bold title, no border, the
     * contents indented under it */
    GtkWidget *label = gtk_label_new (NULL);
    gchar *markup = g_markup_printf_escaped ("<b>%s</b>", title);

    gtk_label_set_markup (GTK_LABEL (label), markup);
    g_free (markup);
    frame = gtk_frame_new (NULL);
    gtk_frame_set_label_widget (GTK_FRAME (frame), label);
    gtk_frame_set_shadow_type (GTK_FRAME (frame), GTK_SHADOW_NONE);
    gtk_widget_set_margin_start (grid, 18);
    gtk_widget_set_margin_top (grid, 6);
    gtk_widget_set_margin_bottom (grid, 6);
    gtk_container_add (GTK_CONTAINER (frame), grid);
  }
#endif
  gtk_box_pack_start (GTK_BOX (box), frame, FALSE, TRUE, 0);

  return grid;
}



gboolean
speech_page_connect (SpeechPage *page)
{
  gchar *error = NULL;
  gchar *message;

  if (page->connection != NULL)
    return TRUE;

  page->connection = spd_open2 (PACKAGE, "main", NULL,
                                SPD_MODE_SINGLE, NULL, TRUE, &error);
  if (page->connection == NULL)
    {
      message = g_strdup_printf (_("Cannot connect to Speech Dispatcher: %s"),
                                 error != NULL ? error : _("unknown error"));
      speech_page_show_message (page, GTK_MESSAGE_WARNING, message);
      g_free (message);
      g_free (error);
      return FALSE;
    }

  return TRUE;
}



/* "Add voices…" ends the voice list of every synthesizer that has a voice
 * list: the same for all of them. Models are a separate window, "More
 * Models…" of the synthesizer list. */
gboolean
speech_page_can_add_voices (SpeechPage *page)
{
  gchar    *module = speech_page_get_module (page);
  gboolean  can = module != NULL && *module != '\0';

  g_free (module);
  return can;
}

static void speech_page_add_voices (SpeechPage *page, GtkComboBox *combo);
static void speech_page_more_models (SpeechPage *page, GtkComboBox *combo);
static void speech_page_voices_changed (gpointer data);
static void speech_page_update_test_text (SpeechPage *page, const gchar *language);

static void
speech_page_voice_changed (GtkComboBox *combo,
                           SpeechPage  *page)
{
  const gchar *name = gtk_combo_box_get_active_id (combo);
  SPDVoice    *voice;
  GError      *error = NULL;
  gchar       *module;
  gchar       *language;
  gchar       *type;
  gchar       *message;

  if (name != NULL && strcmp (name, SPEECH_PAGE_ADD_VOICES_ID) == 0)
    {
      if (!page->updating)
        speech_page_add_voices (page, combo);
      return;
    }
  if (name != NULL)
    g_object_set_data_full (G_OBJECT (combo), "last-id", g_strdup (name), g_free);
  if (page->updating || name == NULL)
    return;

  module = speech_page_get_module (page);
  language = speech_page_get_language (page);
  type = speech_page_get_voice_type (page);
  voice = speech_page_find_voice (page, name, language);
  /* an emptied test field gets the sentence of the language again */
  speech_page_update_test_text (page, language);

  /* the module knows the language as its voice says, e.g. "ru", not "ru-RU" */
  if (voice != NULL && module != NULL
      && !speechd_module_set_voice (module, voice->language, type, name,
                                    &error))
    {
      message = g_strdup_printf (_("Failed to save the voice: %s"),
                                 error->message);
      speech_page_show_message (page, GTK_MESSAGE_ERROR, message);
      g_free (message);
      g_error_free (error);
    }
  else if (voice != NULL && module != NULL)
    {
      if (!speechd_module_reads_changes (module))
        page->reload_pending = TRUE;
      speech_page_queue_save (page);
      speech_page_sync_preload_full (page, TRUE);
      speech_page_request_load (page);
    }

  g_free (type);
  g_free (language);
  g_free (module);
}



static void
speech_page_use_module (SpeechPage  *page,
                        const gchar *module)
{
  gchar       *language = speech_page_get_language (page);
  const gchar *model = speech_page_get_model (page);

  /* a module that only could download the voice is not configured yet:
   * speechd would read with another one */
  if (speech_page_model_installed (page, language, model)
      || !speech_page_module_can_install (page, module, language, model))
    {
      speech_page_store_module (page, module);
      speech_page_queue_save (page);
    }
  g_free (language);

  speech_page_load_voices (page);
  speech_page_update_voices (page);
  speech_page_retry_if_empty (page);
  speech_page_sync_preload (page);
  speech_page_request_load (page);
}

/* Another model ("Synthesizer"): the engine list follows, and the configured
 * module changes when it does not run the model; a voice of the model is
 * then chosen and saved */
static void
speech_page_model_changed (GtkComboBox *combo,
                           SpeechPage  *page)
{
  const gchar *model = gtk_combo_box_get_active_id (combo);
  gchar       *module;

  if (model != NULL && strcmp (model, SPEECH_PAGE_MORE_MODELS_ID) != 0)
    g_object_set_data_full (G_OBJECT (combo), "last-id", g_strdup (model), g_free);
  if (model != NULL && strcmp (model, SPEECH_PAGE_MORE_MODELS_ID) == 0)
    {
      if (!page->updating)
        speech_page_more_models (page, combo);
      return;
    }
  if (page->updating || model == NULL)
    return;

  speech_page_begin_load (page);
  g_free (page->model);
  page->model = g_strdup (model);

  page->updating = TRUE;
  page->prefer_device = TRUE;
  speech_page_fill_modules (page);
  page->prefer_device = FALSE;
  page->updating = FALSE;
  module = speech_page_get_module (page);
  if (module != NULL && *module != '\0')
    {
      speech_page_use_module (page, module);
      speech_page_ensure_voice (page, NULL);
    }
  g_free (module);
}

/* @wanted is the other variant of the module in use: configures it, with
 * the same voice */
void
speech_page_switch_device (SpeechPage  *page,
                           const gchar *wanted)
{
  gchar   *voice = g_strdup (gtk_combo_box_get_active_id (
                               GTK_COMBO_BOX (page->voice_combo)));
  gboolean updating = page->updating;
  /* @wanted may be a string of the list filled again below */
  gchar   *module = g_strdup (wanted);

  speech_page_store_module (page, module);
  page->updating = TRUE;
  speech_page_fill_modules (page);
  page->updating = updating;
  speech_page_use_module (page, module);
  /* the same voice on the other device, also over the one configured
   * there ("changed" saves it) */
  if (voice != NULL)
    gtk_combo_box_set_active_id (GTK_COMBO_BOX (page->voice_combo), voice);
  speech_page_ensure_voice (page, NULL);
  g_free (module);
  g_free (voice);
}

/* Switches between the module and its "-vulkan-rs" variant; the engine
 * entry stands for both and takes the id of the one in use */
static void
speech_page_gpu_toggled (GObject    *button,
                         GParamSpec *pspec,
                         SpeechPage *page)
{
  gchar   *module, *base, *wanted;

  if (page->updating)
    return;

  speech_page_begin_load (page);
  module = speech_page_get_module (page);
  base = speechd_module_cpu_variant (module);
  if (base == NULL)
    base = g_strdup (module);
  wanted = gtk_switch_get_active (GTK_SWITCH (button))
             ? speech_page_gpu_twin (page, base) : g_strdup (base);

  /* the user's choice of device is kept for this synthesizer */
  speech_page_keep_processor (speech_page_get_model (page),
                              gtk_switch_get_active (GTK_SWITCH (button))
                                ? NULL : "user");

  if (wanted != NULL && g_strcmp0 (wanted, module) != 0)
    speech_page_switch_device (page, wanted);
  else
    {
      /* nothing to load: end what speech_page_begin_load () started */
      speech_page_request_load (page);
      speech_page_sync_gpu (page);
    }

  g_free (wanted);
  g_free (base);
  g_free (module);
}



/* The test sentence for a language code like "ru" or "en-US", or NULL */
static const gchar *
speech_page_get_test_text (const gchar *language)
{
  gsize len;
  guint i;

  if (language == NULL)
    return NULL;

  len = strcspn (language, "-_");
  for (i = 0; i < G_N_ELEMENTS (test_texts); i++)
    if (strlen (test_texts[i].language) == len
        && g_ascii_strncasecmp (test_texts[i].language, language, len) == 0)
      return test_texts[i].text;

  return NULL;
}



/* the whole text of the test field */
static gchar *
speech_page_get_view_text (SpeechPage *page)
{
  GtkTextBuffer *buffer = gtk_text_view_get_buffer (GTK_TEXT_VIEW (page->test_view));
  GtkTextIter start, end;

  gtk_text_buffer_get_bounds (buffer, &start, &end);
  return gtk_text_buffer_get_text (buffer, &start, &end, FALSE);
}



/* Shows the sentence of the language, unless the user has typed another text */
static void
speech_page_update_test_text (SpeechPage  *page,
                              const gchar *language)
{
  const gchar *text = speech_page_get_test_text (language);
  GtkTextBuffer *buffer;
  gchar *current;
  gboolean kept;

  /* no sentence for this language: English rather than the sentence of the
   * language chosen before */
  if (text == NULL)
    text = speech_page_get_test_text ("en");

  if (page->test_view == NULL)
    return;

  buffer = gtk_text_view_get_buffer (GTK_TEXT_VIEW (page->test_view));
  current = speech_page_get_view_text (page);
  /* an emptied field is no text of the user's: it gets the sentence again */
  kept = page->test_text != NULL && *g_strstrip (current) != '\0'
         && g_strcmp0 (current, page->test_text) != 0;
  g_free (current);
  if (kept)
    return;

  gtk_text_buffer_set_text (buffer, text, -1);
  page->test_text = text;
}



/* Writes the typed language to the configuration. Only an empty entry or
 * a code like "ru" or "pt-BR" is written; mistyped text ("и") keeps the
 * saved language. */
static void
speech_page_store_language (SpeechPage  *page,
                            const gchar *language)
{
  if (*language == '\0')
    {
      speechd_config_unset (page->config, "DefaultLanguage");
      speech_page_queue_save (page);
    }
  else if (speech_page_is_language_code (language))
    {
      speechd_config_set (page->config, "DefaultLanguage", language);
      speech_page_queue_save (page);
    }
}



static gboolean
speech_page_apply_language (gpointer data)
{
  SpeechPage *page = data;
  gchar      *language;
  gchar      *previous;
  gchar      *chosen;
  gboolean    keep;

  page->language_id = 0;
  previous = page->model_combo == NULL ? NULL : g_strdup (
    gtk_combo_box_get_active_id (GTK_COMBO_BOX (page->model_combo)));

  language = page->typed_language;
  page->typed_language = NULL;
  speech_page_store_language (page, language);
  speech_page_update_test_text (page, *language != '\0' ? language : DEFAULT_LANGUAGE);

  /* the synthesizer may change with the language: its "changed" handler is
   * blocked here, so read the voices of the one now selected. The model
   * follows the configuration of the language; for a language with nothing
   * chosen yet the current one stays, when it speaks it. */
  chosen = *language != '\0'
    ? speechd_config_get_language_module (page->config, language) : NULL;
  keep = chosen == NULL && previous != NULL
         && speech_page_is_language_code (language)
         && speech_page_model_installed (page, language, previous);
  g_clear_pointer (&page->model, g_free);
  if (keep)
    page->model = g_strdup (previous);
  page->updating = TRUE;
  speech_page_fill_models (page);
  speech_page_fill_modules (page);
  page->updating = FALSE;
  keep = keep && page->model_combo != NULL
         && g_strcmp0 (previous, gtk_combo_box_get_active_id (
                         GTK_COMBO_BOX (page->model_combo))) == 0;
  g_free (chosen);
  chosen = speech_page_get_module (page);
  if (keep && chosen != NULL && *chosen != '\0')
    {
      /* as after choosing it: the engine and a voice of it are saved, or
       * another synthesizer would speak than the one shown */
      speech_page_use_module (page, chosen);
      speech_page_ensure_voice (page, NULL);
    }
  else
    {
      speech_page_load_voices (page);
      speech_page_update_voices (page);
      speech_page_retry_if_empty (page);
      speech_page_sync_preload (page);
      speech_page_request_load (page);
    }

  g_free (chosen);
  g_free (previous);
  g_free (language);

  return G_SOURCE_REMOVE;
}



/* Applied once typing pauses: replacing the selected text empties the
 * entry for a moment, which must not reset the language */
static void
speech_page_language_changed (GtkComboBox *combo,
                              SpeechPage  *page)
{
  if (page->updating)
    return;

  g_free (page->typed_language);
  page->typed_language = speech_page_entry_language (page);

  if (page->language_id != 0)
    g_source_remove (page->language_id);
  page->language_id = g_timeout_add (LANGUAGE_DELAY_MS,
                                     speech_page_apply_language, page);
}



static void
speech_page_choice_changed (GtkComboBox *combo,
                            SpeechPage  *page)
{
  const gchar *key = g_object_get_data (G_OBJECT (combo), "speechd-key");
  const gchar *id = gtk_combo_box_get_active_id (combo);

  if (page->updating || id == NULL)
    return;

  if (*id == '\0')
    speechd_config_unset (page->config, key);
  else
    speechd_config_set (page->config, key, id);
  /* the test sentence cannot choose the output over its connection */
  if (g_strcmp0 (key, "AudioOutputMethod") == 0)
    page->reload_pending = TRUE;
  speech_page_queue_save (page);
}



static void
speech_page_percent_changed (GtkSpinButton *spin,
                             SpeechPage    *page)
{
  const gchar *key = g_object_get_data (G_OBJECT (spin), "speechd-key");

  if (page->updating)
    return;

  speechd_config_set_int (page->config, key,
                          gtk_spin_button_get_value_as_int (spin));
  speech_page_queue_save (page);
}



static gint
speech_page_choice_index (GtkWidget    *combo,
                          const Choice *choices,
                          guint         n_choices)
{
  const gchar *id = gtk_combo_box_get_active_id (GTK_COMBO_BOX (combo));
  guint        i;

  for (i = 0; id != NULL && i < n_choices; i++)
    if (strcmp (choices[i].id, id) == 0)
      return i;

  return 0;
}

static void
speech_page_window_active (GObject    *window,
                           GParamSpec *pspec,
                           gpointer    box)
{
  SpeechPage *page = g_object_get_data (G_OBJECT (box), "speech-page");
  struct stat st;

  if (page == NULL || page->config == NULL || page->refill_id != 0
      || !gtk_window_is_active (GTK_WINDOW (window))
      || !speech_page_server_stat (&st)
      || (st.st_dev == page->server_dev && st.st_ino == page->server_ino))
    return;

  page->server_dev = st.st_dev;
  page->server_ino = st.st_ino;
  page->refill_id = g_idle_add (speech_page_refill_modules, page);
}



static void
speech_page_hierarchy_changed (GtkWidget *box,
                               GtkWidget *previous,
                               gpointer   data)
{
  GtkWidget *toplevel = gtk_widget_get_toplevel (box);

  if (!GTK_IS_WINDOW (toplevel))
    return;
  g_signal_connect_object (toplevel, "notify::is-active",
                           G_CALLBACK (speech_page_window_active), box, 0);
  g_signal_handlers_disconnect_by_func (box, speech_page_hierarchy_changed, data);
}



/* Voices were installed or removed: the server reads them on a reload */
static void
speech_page_voices_changed (gpointer data)
{
  SpeechPage *page = data;

  page->reload_pending = TRUE;
  speech_page_queue_save (page);
  if (page->refill_id != 0)
    g_source_remove (page->refill_id);
  page->refill_id = g_timeout_add (SAVE_DELAY_MS + REFILL_DELAY_MS,
                                   speech_page_refill_modules, page);
}



/* Puts the combo back on the entry it had before an installer entry was
 * chosen */
static void
speech_page_restore_combo (SpeechPage  *page,
                           GtkComboBox *combo)
{
  const gchar *last = g_object_get_data (G_OBJECT (combo), "last-id");
  gboolean     updating = page->updating;

  page->updating = TRUE;
  if (last == NULL || !gtk_combo_box_set_active_id (combo, last))
    gtk_combo_box_set_active (combo, -1);
  page->updating = updating;
}

/* "Add voices…": downloads voices for the synthesizer */
static void
speech_page_add_voices (SpeechPage  *page,
                        GtkComboBox *combo)
{
  GtkWidget *toplevel = gtk_widget_get_toplevel (GTK_WIDGET (combo));
  gchar     *language = speech_page_get_language (page);
  gchar     *module = speech_page_get_module (page);

  speech_page_restore_combo (page, combo);
  /* a list-style combo box is still open here, over the window to come */
  gtk_combo_box_popdown (combo);
  /* audio.cpp: its models are not voices, only Piper has voices to add */
  if (module != NULL && g_str_has_prefix (module, "audiocpp"))
    {
      const gchar *model = speech_page_get_model (page);
      const gchar *source = "audiocpp:none";

      if (g_strcmp0 (model, "piper") == 0)
        source = "audiocpp:piper";
      /* a model not installed yet comes with its voices: More Models */
      else if (!speech_page_model_installed (page, language, model)
               && speech_page_module_can_install (page, module, language, model))
        source = "audiocpp";

      g_free (module);
      module = g_strdup (source);
    }
  if (module == NULL || !voice_installer_has_source (module))
    {
      GtkWidget *dialog = gtk_message_dialog_new (GTK_IS_WINDOW (toplevel) ? GTK_WINDOW (toplevel) : NULL,
                                                  GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                                                  GTK_MESSAGE_INFO, GTK_BUTTONS_CLOSE,
                                                  "%s", _("This synthesizer has no voices to download yet."));

      gtk_dialog_run (GTK_DIALOG (dialog));
      gtk_widget_destroy (dialog);
    }
  else
    voice_installer_show (GTK_IS_WINDOW (toplevel) ? GTK_WINDOW (toplevel) : NULL,
                          module, language, speech_page_voices_changed, page);
  g_free (module);
  g_free (language);
}

/* "More Models…": the models of audio.cpp the packages cannot hold
 * (Supertonic 3, ...) */
static void
speech_page_more_models (SpeechPage  *page,
                         GtkComboBox *combo)
{
  GtkWidget *toplevel = gtk_widget_get_toplevel (GTK_WIDGET (combo));
  gchar     *language = speech_page_get_language (page);

  speech_page_restore_combo (page, combo);
  gtk_combo_box_popdown (combo);
  voice_installer_show (GTK_IS_WINDOW (toplevel) ? GTK_WINDOW (toplevel) : NULL,
                        "audiocpp", language, speech_page_voices_changed, page);
  g_free (language);
}



/* Shrinks @toplevel to its content after something in it got smaller.
 * Not a maximized, tiled or full screen window: the window manager keeps
 * its size, and asking for another one there left parts of the dialog
 * drawn at their old place (the directory entry over the row above). */
void
speech_page_shrink_window (GtkWidget *toplevel)
{
  GdkWindow *window;
  gint       width;

  if (!GTK_IS_WINDOW (toplevel) || !gtk_widget_get_realized (toplevel))
    return;
  window = gtk_widget_get_window (toplevel);
  if (gdk_window_get_state (window)
      & (GDK_WINDOW_STATE_MAXIMIZED | GDK_WINDOW_STATE_FULLSCREEN
         | GDK_WINDOW_STATE_TILED | GDK_WINDOW_STATE_TOP_TILED
         | GDK_WINDOW_STATE_BOTTOM_TILED | GDK_WINDOW_STATE_LEFT_TILED
         | GDK_WINDOW_STATE_RIGHT_TILED))
    return;
  gtk_window_get_size (GTK_WINDOW (toplevel), &width, NULL);
  gtk_window_resize (GTK_WINDOW (toplevel), width, 1);
}

/* A window does not get smaller by itself when a child is hidden */
static void
speech_page_hide_modules_bar (SpeechPage *page)
{
  gtk_widget_hide (page->modules_bar);
  speech_page_shrink_window (gtk_widget_get_toplevel (page->modules_bar));
}



static void
speech_page_modules_response (GtkInfoBar *bar,
                              gint        response,
                              SpeechPage *page)
{
  GError *error = NULL;
  gchar  *message;

  if (response != GTK_RESPONSE_ACCEPT)
    {
      speech_page_hide_modules_bar (page);
      return;
    }

  if (page->save_id != 0)
    {
      g_source_remove (page->save_id);
      page->save_id = 0;
    }

  if (!speechd_config_use_detected_modules (page->config, &error)
      || !speechd_config_save (page->config, &error)
      || !speechd_server_reload (&error))
    {
      message = g_strdup_printf (_("Failed to apply the settings: %s"),
                                 error->message);
      speech_page_show_message (page, GTK_MESSAGE_ERROR, message);
      g_free (message);
      g_error_free (error);
      return;
    }

  speech_page_hide_modules_bar (page);

  if (page->refill_id != 0)
    g_source_remove (page->refill_id);
  page->refill_id = g_timeout_add (REFILL_DELAY_MS,
                                   speech_page_refill_modules, page);
}



/* Speaks with the values shown in the dialog, set explicitly on our own
 * connection, so the test does not wait for the server reload. */
static void
speech_page_test_clicked (GtkButton  *button,
                          SpeechPage *page)
{
  const gchar *module;
  gchar       *language;
  gchar       *text;
  gint         i;

  if (!speech_page_connect (page))
    return;

  /* the language first: speechd's SET LANGUAGE switches the connection to
   * the LanguageDefaultModule it read at its last start, which would
   * override the module chosen here */
  language = speech_page_get_language (page);
  spd_set_language (page->connection, language);
  g_free (language);

  module = gtk_combo_box_get_active_id (GTK_COMBO_BOX (page->module_combo));
  if (module != NULL && *module != '\0')
    spd_set_output_module (page->connection, module);

  i = speech_page_choice_index (page->voice_type_combo, speech_page_voice_types,
                                G_N_ELEMENTS (speech_page_voice_types));
  spd_set_voice_type (page->connection, SPD_MALE1 + i);
  if (gtk_widget_get_sensitive (page->voice_combo)
      && gtk_combo_box_get_active_id (GTK_COMBO_BOX (page->voice_combo)) != NULL)
    spd_set_synthesis_voice (page->connection,
                             gtk_combo_box_get_active_id (
                               GTK_COMBO_BOX (page->voice_combo)));

  spd_set_voice_rate (page->connection,
                      gtk_spin_button_get_value_as_int (GTK_SPIN_BUTTON (page->rate_spin)));
  spd_set_voice_pitch (page->connection,
                       gtk_spin_button_get_value_as_int (GTK_SPIN_BUTTON (page->pitch_spin)));
  spd_set_volume (page->connection,
                  gtk_spin_button_get_value_as_int (GTK_SPIN_BUTTON (page->volume_spin)));

  i = speech_page_choice_index (page->punctuation_combo, punctuation_modes,
                                G_N_ELEMENTS (punctuation_modes));
  spd_set_punctuation (page->connection, punctuation_values[i]);

  i = speech_page_choice_index (page->capital_combo, capital_modes,
                                G_N_ELEMENTS (capital_modes));
  spd_set_capital_letters (page->connection, capital_values[i]);

  text = speech_page_get_view_text (page);
  g_strstrip (text);
  if (*text != '\0')
    {
      spd_cancel (page->connection);
      if (spd_say (page->connection, SPD_TEXT, text) < 0)
        speech_page_show_message (page, GTK_MESSAGE_WARNING,
                                  _("Speech Dispatcher did not accept the text."));
      else
        speech_page_watch_synth (page);
    }
  g_free (text);
}



static void
speech_page_stop_clicked (GtkButton  *button,
                          SpeechPage *page)
{
  if (page->connection != NULL)
    spd_cancel (page->connection);
  speech_page_stop_synth_watch (page);
}



static void
speech_page_free (gpointer data)
{
  SpeechPage *page = data;

  page->closing = TRUE;
  /* a language typed just before closing is still saved */
  if (page->language_id != 0)
    {
      g_source_remove (page->language_id);
      speech_page_store_language (page, page->typed_language);
    }
  g_free (page->typed_language);
  g_free (page->undo_before);
  g_clear_pointer (&page->undo_stack, g_ptr_array_unref);
  g_clear_pointer (&page->redo_stack, g_ptr_array_unref);
  speech_page_homographs_free (page);

  speech_page_apply (page);

  if (page->refill_id != 0)
    g_source_remove (page->refill_id);
  if (page->watch_id != 0)
    g_source_remove (page->watch_id);
  if (page->fit_id != 0)
    g_source_remove (page->fit_id);
  if (page->pending_id != 0)
    g_source_remove (page->pending_id);
  if (page->synth_id != 0)
    g_source_remove (page->synth_id);

  if (page->connection != NULL)
    spd_close (page->connection);

  speech_page_release_loads (page);
  g_hash_table_destroy (page->load_requested);
  g_free (page->gpu_trying);
  g_free (page->load_note);
  if (page->load_monitor != NULL)
    {
      g_signal_handlers_disconnect_by_data (page->load_monitor, page);
      g_object_unref (page->load_monitor);
    }

  if (page->voices != NULL)
    free_spd_voices (page->voices);
  g_strfreev (page->modules);
  g_hash_table_destroy (page->module_languages);
  g_hash_table_destroy (page->module_voices);
  g_free (page->model);
  g_ptr_array_free (page->languages, TRUE);
  g_ptr_array_free (page->installable, TRUE);

  speechd_config_free (page->config);
  g_free (page);
}



void
speech_page_flush (GtkWidget *widget)
{
  SpeechPage *page = g_object_get_data (G_OBJECT (widget), "speech-page");

  if (page != NULL)
    {
      speech_page_apply (page);
      speech_page_release_loads (page);
    }
}



/* "Stop" is half of the right column, however wide the translations make it;
 * a size group would only give "Close" the width of the word */
static void
speech_page_stop_allocated (GtkWidget     *stop,
                            GtkAllocation *allocation,
                            GtkWidget     *close)
{
  gint width;

  gtk_widget_get_size_request (close, &width, NULL);
  if (width != allocation->width)
    gtk_widget_set_size_request (close, allocation->width, -1);
}



void
speech_page_add_close (GtkWidget *widget,
                       GtkWidget *button)
{
  SpeechPage *page = g_object_get_data (G_OBJECT (widget), "speech-page");

  g_return_if_fail (page != NULL);

  /* at the right end of the row of "Output", as wide as "Stop" above */
  gtk_box_pack_end (GTK_BOX (page->bottom_box), button, FALSE, FALSE, 0);
  g_signal_connect_object (page->stop_button, "size-allocate",
                           G_CALLBACK (speech_page_stop_allocated), button, 0);
}



static void
speech_page_bind_choice (SpeechPage   *page,
                         GtkWidget    *combo,
                         const gchar  *key,
                         const Choice *choices,
                         guint         n_choices,
                         const gchar  *fallback)
{
  gchar *value;

  value = speechd_config_get (page->config, key);
  speech_page_combo_select (combo, choices, n_choices, value, fallback);
  g_free (value);

  g_object_set_data (G_OBJECT (combo), "speechd-key", (gpointer) key);
  g_signal_connect (combo, "changed",
                    G_CALLBACK (speech_page_choice_changed), page);
}



static GtkWidget *
speech_page_bind_percent (SpeechPage  *page,
                          const gchar *key,
                          gint         fallback)
{
  GtkWidget *spin;

  spin = speech_page_percent_new (speechd_config_get_int (page->config, key,
                                                          fallback));
  g_object_set_data (G_OBJECT (spin), "speechd-key", (gpointer) key);
  g_signal_connect (spin, "value-changed",
                    G_CALLBACK (speech_page_percent_changed), page);

  return spin;
}



/* the height of one line of text in widget, in pixels */
static gint
speech_page_line_height (GtkWidget *widget)
{
  PangoLayout *layout = gtk_widget_create_pango_layout (widget, "Ag");
  gint height;

  pango_layout_get_pixel_size (layout, NULL, &height);
  g_object_unref (layout);
  return height;
}



/* Sets the height of the test text to its lines, at most TEST_MAX_LINES:
 * a dialog does not grow by itself when only the natural height grows,
 * so the minimum height follows the text. */
static gboolean
speech_page_fit_test_text (gpointer data)
{
  SpeechPage  *page = data;
  GtkTextView *view = GTK_TEXT_VIEW (page->test_view);
  GtkWidget   *scrolled = gtk_widget_get_parent (page->test_view);
  GtkWidget   *toplevel;
  GtkTextIter  end;
  gint         y, height, line, old;

  page->fit_id = 0;
  gtk_text_buffer_get_end_iter (gtk_text_view_get_buffer (view), &end);
  gtk_text_view_get_line_yrange (view, &end, &y, &height);
  line = speech_page_line_height (page->test_view);
  /* a scroll bar only when needed: even hidden it keeps the field high */
  if (y + height > line * TEST_MAX_LINES)
    gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scrolled),
                                    GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  else
    {
      gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scrolled),
                                      GTK_POLICY_NEVER, GTK_POLICY_NEVER);
      /* the view scrolled to the cursor while it was lower: back to the top */
      gtk_adjustment_set_value (gtk_scrollable_get_vadjustment (GTK_SCROLLABLE (view)), 0);
    }
  height = CLAMP (y + height, line, line * TEST_MAX_LINES)
           + gtk_text_view_get_top_margin (view) + gtk_text_view_get_bottom_margin (view);
  old = gtk_scrolled_window_get_min_content_height (GTK_SCROLLED_WINDOW (scrolled));
  if (height == old)
    return G_SOURCE_REMOVE;

  gtk_scrolled_window_set_min_content_height (GTK_SCROLLED_WINDOW (scrolled), height);
  /* a window keeps its size when its content gets smaller: shrink it */
  toplevel = gtk_widget_get_toplevel (page->test_view);
  if (height < old)
    speech_page_shrink_window (toplevel);
  return G_SOURCE_REMOVE;
}

/* after a change of the text or of the width (the lines wrap anew), once
 * the view has laid the text out */
static void
speech_page_queue_fit (SpeechPage *page)
{
  if (page->fit_id == 0)
    page->fit_id = g_idle_add_full (GTK_TEXT_VIEW_PRIORITY_VALIDATE + 1,
                                    speech_page_fit_test_text, page, NULL);
}

static void
speech_page_test_view_allocated (GtkWidget     *view,
                                 GdkRectangle  *allocation,
                                 SpeechPage    *page)
{
  speech_page_queue_fit (page);
}



/* Undo for the test text: GtkTextView has none. Each user action keeps the
 * text before it; typing within UNDO_MERGE_US is one step. */
#define UNDO_MERGE_US (800 * 1000)
#define UNDO_MAX 200

static void
speech_page_undo_begin (GtkTextBuffer *buffer,
                        SpeechPage    *page)
{
  GtkTextIter start, end;

  if (page->undoing)
    return;
  g_free (page->undo_before);
  gtk_text_buffer_get_bounds (buffer, &start, &end);
  page->undo_before = gtk_text_buffer_get_text (buffer, &start, &end, FALSE);
}

static void
speech_page_undo_end (GtkTextBuffer *buffer,
                      SpeechPage    *page)
{
  GtkTextIter start, end;
  gchar      *now;
  gint64      t = g_get_monotonic_time ();

  if (page->undoing || page->undo_before == NULL)
    return;
  gtk_text_buffer_get_bounds (buffer, &start, &end);
  now = gtk_text_buffer_get_text (buffer, &start, &end, FALSE);
  if (g_strcmp0 (now, page->undo_before) != 0)
    {
      if (t - page->undo_time > UNDO_MERGE_US || page->undo_stack->len == 0)
        {
          g_ptr_array_add (page->undo_stack, page->undo_before);
          page->undo_before = NULL;
          if (page->undo_stack->len > UNDO_MAX)
            g_ptr_array_remove_index (page->undo_stack, 0);
        }
      g_ptr_array_set_size (page->redo_stack, 0);
      page->undo_time = t;
    }
  g_free (now);
}

static void
speech_page_undo_step (SpeechPage *page,
                       gboolean    redo)
{
  GtkTextBuffer *buffer = gtk_text_view_get_buffer (GTK_TEXT_VIEW (page->test_view));
  GPtrArray     *from = redo ? page->redo_stack : page->undo_stack;
  GPtrArray     *to = redo ? page->undo_stack : page->redo_stack;
  gchar         *target;

  if (from->len == 0)
    return;
  target = g_ptr_array_steal_index (from, from->len - 1);
  g_ptr_array_add (to, speech_page_get_view_text (page));
  page->undoing = TRUE;
  gtk_text_buffer_set_text (buffer, target, -1);
  page->undoing = FALSE;
  page->undo_time = 0;
  g_free (target);
}

/* Ctrl+Enter in the test text speaks it; Enter alone starts a new line */
static gboolean
speech_page_test_key_press (GtkWidget   *view,
                            GdkEventKey *event,
                            SpeechPage  *page)
{
  if ((event->keyval == GDK_KEY_Return || event->keyval == GDK_KEY_KP_Enter)
      && (event->state & gtk_accelerator_get_default_mod_mask ()) == GDK_CONTROL_MASK)
    {
      speech_page_test_clicked (NULL, page);
      return GDK_EVENT_STOP;
    }
  if ((event->state & GDK_CONTROL_MASK) != 0 && (event->state & GDK_MOD1_MASK) == 0)
    {
      guint key = gdk_keyval_to_lower (event->keyval);
      gboolean shift = (event->state & GDK_SHIFT_MASK) != 0;

      /* the Cyrillic letters on the same keys: я = z, н = y */
      if (key == GDK_KEY_z || key == GDK_KEY_Cyrillic_ya)
        {
          speech_page_undo_step (page, shift);
          return GDK_EVENT_STOP;
        }
      if (key == GDK_KEY_y || key == GDK_KEY_Cyrillic_en)
        {
          speech_page_undo_step (page, TRUE);
          return GDK_EVENT_STOP;
        }
    }
  return GDK_EVENT_PROPAGATE;
}



GtkWidget *
speech_page_new (void)
{
  SpeechPage *page;
  GtkWidget  *box;
  GtkWidget  *grid;
  GtkWidget  *entry;
  GtkWidget  *button;
  GtkWidget  *hbox;
  GtkWidget  *label;
  GtkWidget  *scrolled;
  GError     *error = NULL;
  gchar      *value;
  gchar      *text;
  gboolean    first_start;

  page = g_new0 (SpeechPage, 1);
  page->module_languages =
    g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
                           (GDestroyNotify) g_ptr_array_unref);
  page->module_voices =
    g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
                           (GDestroyNotify) free_spd_voices);
  page->load_requested = g_hash_table_new_full (g_str_hash, g_str_equal,
                                                g_free, NULL);
  page->languages = g_ptr_array_new_with_free_func (g_free);
  page->installable = g_ptr_array_new_with_free_func (g_free);

  if (label_size_group == NULL)
    label_size_group = gtk_size_group_new (GTK_SIZE_GROUP_HORIZONTAL);
  if (combo_size_group == NULL)
    combo_size_group = gtk_size_group_new (GTK_SIZE_GROUP_HORIZONTAL);
  if (percent_label_size_group == NULL)
    percent_label_size_group = gtk_size_group_new (GTK_SIZE_GROUP_HORIZONTAL);
  if (right_size_group == NULL)
    right_size_group = gtk_size_group_new (GTK_SIZE_GROUP_HORIZONTAL);

  box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  gtk_container_set_border_width (GTK_CONTAINER (box), 12);
  g_object_set_data_full (G_OBJECT (box), "speech-page", page,
                          speech_page_free);
  g_signal_connect (box, "hierarchy-changed",
                    G_CALLBACK (speech_page_hierarchy_changed), NULL);

  page->info_bar = gtk_info_bar_new ();
  page->info_label = gtk_label_new (NULL);
  gtk_label_set_line_wrap (GTK_LABEL (page->info_label), TRUE);
  gtk_label_set_width_chars (GTK_LABEL (page->info_label), 40);
  gtk_label_set_xalign (GTK_LABEL (page->info_label), 0.0);
  /* errors are copied into bug reports and searches */
  gtk_label_set_selectable (GTK_LABEL (page->info_label), TRUE);
  gtk_container_add (GTK_CONTAINER (gtk_info_bar_get_content_area (
                       GTK_INFO_BAR (page->info_bar))), page->info_label);
  gtk_widget_show (page->info_label);
  gtk_widget_set_no_show_all (page->info_bar, TRUE);
  gtk_box_pack_start (GTK_BOX (box), page->info_bar, FALSE, TRUE, 0);

  page->config = speechd_config_load (&error);
  if (page->config == NULL)
    {
      text = g_strdup_printf (_("Failed to read the settings: %s"),
                              error->message);
      speech_page_show_message (page, GTK_MESSAGE_ERROR, text);
      g_free (text);
      g_error_free (error);
      return box;
    }

  /* full copies of our modules' files, made by older versions, become the
   * options that differ from the system files. What the modules use stays
   * the same, so the server is not reloaded (that would cut off speech
   * because the dialog was opened) */
  speechd_modules_migrate ();

  /* AddModule lines hide every module that is not listed */
  page->modules_bar = gtk_info_bar_new_with_buttons (
    _("_Use All"), GTK_RESPONSE_ACCEPT, NULL);
  gtk_info_bar_set_message_type (GTK_INFO_BAR (page->modules_bar),
                                 GTK_MESSAGE_QUESTION);
  gtk_info_bar_set_show_close_button (GTK_INFO_BAR (page->modules_bar), TRUE);
  label = gtk_label_new (_("Your settings list the synthesizers to load, so "
                           "synthesizers installed later are not offered. "
                           "Use all installed synthesizers?"));
  gtk_label_set_line_wrap (GTK_LABEL (label), TRUE);
  /* the window height is computed for the narrowest wrapping */
  gtk_label_set_width_chars (GTK_LABEL (label), 40);
  gtk_label_set_xalign (GTK_LABEL (label), 0.0);
  gtk_container_add (GTK_CONTAINER (gtk_info_bar_get_content_area (
                       GTK_INFO_BAR (page->modules_bar))), label);
  gtk_widget_show (label);
  gtk_widget_set_no_show_all (page->modules_bar, TRUE);
  gtk_box_pack_start (GTK_BOX (box), page->modules_bar, FALSE, TRUE, 0);
  g_signal_connect (page->modules_bar, "response",
                    G_CALLBACK (speech_page_modules_response), page);
  if (speechd_config_has_module_list (page->config))
    gtk_widget_show (page->modules_bar);

  page->updating = TRUE;

  /* Voice */
  grid = speech_page_frame_new (box, _("Voice"));

  /* the language first: it decides which synthesizers can speak */
  speech_page_scan_modules (page);
  page->watch_id = g_timeout_add (WATCH_DELAY_MS, speech_page_watch_modules,
                                  page);

  page->language_combo = gtk_combo_box_text_new_with_entry ();
  entry = gtk_bin_get_child (GTK_BIN (page->language_combo));
  gtk_entry_set_placeholder_text (GTK_ENTRY (entry), DEFAULT_LANGUAGE);
  gtk_widget_set_tooltip_text (page->language_combo,
                               _("A language from the list, or a code like "
                                 "“en-US” or “pt-BR”. Most applications set "
                                 "the language themselves."));
  speech_page_grid_add (grid, 0, _("_Language:"), page->language_combo);
  speech_page_fill_languages (page);
  /* First start (no speechd.conf of the user yet): speechd would read
   * texts without a language in en-US with espeak-ng. Take the language of
   * the desktop; the synthesizer for it is chosen below, and both are saved,
   * so the computer speaks with a real voice before anything is touched. */
  first_start = !g_file_test (speechd_config_get_path (page->config),
                              G_FILE_TEST_EXISTS);
  value = speechd_config_get (page->config, "DefaultLanguage");
  if (first_start && value == NULL)
    {
      value = speech_page_locale_language ();
      if (value != NULL && !speech_page_is_language_code (value))
        g_clear_pointer (&value, g_free);
      if (value != NULL)
        speechd_config_set (page->config, "DefaultLanguage", value);
    }
  speech_page_set_language_text (page, value);
  g_free (value);

  /* the synthesizer (the model: Piper, Kokoro...), then its voice, then
   * the engine that runs it and the device (user, 2026-11-22) */
  page->model_combo = gtk_combo_box_text_new ();
  gtk_widget_set_tooltip_text (page->model_combo,
                               _("The speech synthesizer used when an "
                                 "application does not ask for another one. "
                                 "Only the ones with a voice for the "
                                 "language, installed or to download, are "
                                 "offered."));
  speech_page_grid_add (grid, 1, _("_Synthesizer:"), page->model_combo);
  speech_page_fill_models (page);

  /* not shown: the speechd module the page works with */
  page->module_combo = gtk_combo_box_text_new ();
  gtk_widget_set_no_show_all (page->module_combo, TRUE);
  gtk_grid_attach (GTK_GRID (grid), page->module_combo, 1, 6, 1, 1);
  speech_page_fill_modules (page);
  speech_page_load_voices (page);
  if (first_start)
    {
      const gchar *module = gtk_combo_box_get_active_id (GTK_COMBO_BOX (page->module_combo));
      gchar       *model = gtk_combo_box_text_get_active_text (GTK_COMBO_BOX_TEXT (page->model_combo));

      if (module != NULL && *module != '\0')
        {
          gchar *code = speech_page_get_language (page);
          gchar *language = lang_names_language (code, code);

          g_free (code);
          /* TRANSLATORS: first start of the dialog; %s are the synthesizer
           * and the name of the language (from iso-codes, "German") */
          text = g_strdup_printf (_("Speech now uses the synthesizer %s for "
                                    "the language %s. Its voice is kept "
                                    "loaded, so speech starts at once. Other "
                                    "synthesizers and voices can be chosen "
                                    "below."),
                                  model != NULL ? model : module, language);
          speech_page_show_message (page, GTK_MESSAGE_INFO, text);
          g_free (text);
          g_free (language);
          if (speechd_config_is_dirty (page->config))
            speech_page_queue_save (page);
        }
      g_free (model);
    }
  g_signal_connect (page->model_combo, "changed",
                    G_CALLBACK (speech_page_model_changed), page);
  g_signal_connect (page->language_combo, "changed",
                    G_CALLBACK (speech_page_language_changed), page);

  page->voice_combo = gtk_combo_box_text_new ();
  {
    /* a list under the field: as a menu it puts the selected voice over
     * the field, and a voice near the end of a long list leaves the rest
     * of the menu empty */
    GtkCssProvider *css = gtk_css_provider_new ();

    gtk_css_provider_load_from_data (css,
                                     "combobox { -GtkComboBox-appears-as-list: 1; }",
                                     -1, NULL);
    gtk_style_context_add_provider (gtk_widget_get_style_context (page->voice_combo),
                                    GTK_STYLE_PROVIDER (css),
                                    GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref (css);
  }
  speech_page_grid_add (grid, 2, _("_Voice:"), page->voice_combo);
  g_signal_connect (page->voice_combo, "changed",
                    G_CALLBACK (speech_page_voice_changed), page);
  g_signal_connect (page->voice_combo, "notify::popup-shown",
                    G_CALLBACK (speech_page_voice_popup_shown), NULL);

  page->voice_type_combo = speech_page_combo_new (speech_page_voice_types,
                                                  G_N_ELEMENTS (speech_page_voice_types));
  gtk_widget_set_tooltip_text (page->voice_type_combo,
                               _("The synthesizer maps these types to its "
                                 "own voices"));
  speech_page_grid_add (grid, 3, _("Voice _type:"), page->voice_type_combo);
  page->voice_type_label =
    gtk_grid_get_child_at (GTK_GRID (grid), 0, 3);
  gtk_widget_set_no_show_all (page->voice_type_label, TRUE);
  gtk_widget_set_no_show_all (page->voice_type_combo, TRUE);
  speech_page_bind_choice (page, page->voice_type_combo, "DefaultVoiceType",
                           speech_page_voice_types, G_N_ELEMENTS (speech_page_voice_types), "MALE1");
  speech_page_update_voices (page);

  page->preload_check =
    gtk_check_button_new_with_mnemonic (_("_Load at start"));
  gtk_widget_set_tooltip_text (page->preload_check,
                               _("Load the synthesizer when the speech "
                                 "server starts: the first message is "
                                 "spoken sooner. Otherwise it is loaded "
                                 "when chosen here or with the first "
                                 "message."));
  gtk_widget_set_no_show_all (page->preload_check, TRUE);
  page->keep_check =
    gtk_check_button_new_with_mnemonic (_("_Keep loaded"));
  gtk_widget_set_tooltip_text (page->keep_check,
                               _("Keep the synthesizer in memory. Otherwise "
                                 "it is freed after five minutes without "
                                 "speech and loaded again with the next "
                                 "message."));
  gtk_widget_set_no_show_all (page->keep_check, TRUE);
  /* CPU or GPU; the tooltip names the runtime (speech_page_sync_gpu) */
  page->gpu_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_widget_set_halign (page->gpu_box, GTK_ALIGN_START);
  /* TRANSLATORS: the processor, left of the switch to the graphics card */
  gtk_box_pack_start (GTK_BOX (page->gpu_box), gtk_label_new (_("CPU")),
                      FALSE, FALSE, 0);
  page->gpu_switch = gtk_switch_new ();
  gtk_widget_set_valign (page->gpu_switch, GTK_ALIGN_CENTER);
  gtk_box_pack_start (GTK_BOX (page->gpu_box), page->gpu_switch, FALSE, FALSE, 0);
  /* TRANSLATORS: the graphics card, right of the switch */
  label = gtk_label_new_with_mnemonic (_("_GPU"));
  gtk_label_set_mnemonic_widget (GTK_LABEL (label), page->gpu_switch);
  gtk_box_pack_start (GTK_BOX (page->gpu_box), label, FALSE, FALSE, 0);
  page->load_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  page->load_spinner = gtk_spinner_new ();
  page->load_label = gtk_label_new (NULL);
  /* one line: the row it stands in must not grow; the tooltip has it all.
   * Room for the two usual texts is kept also while there is nothing to say,
   * so the window does not get wider when they appear */
  {
    const gchar *usual[] = { _("Loading the voice…"), _("Synthesizing…") };
    gint         width = 0;

    for (guint n = 0; n < G_N_ELEMENTS (usual); n++)
      {
        PangoLayout *layout = gtk_widget_create_pango_layout (page->load_label,
                                                              usual[n]);
        gint         w;

        pango_layout_get_pixel_size (layout, &w, NULL);
        width = MAX (width, w);
        g_object_unref (layout);
      }
    gtk_widget_set_size_request (page->load_label, width, -1);
  }
  gtk_label_set_ellipsize (GTK_LABEL (page->load_label), PANGO_ELLIPSIZE_END);
  gtk_label_set_max_width_chars (GTK_LABEL (page->load_label), 24);
  gtk_label_set_xalign (GTK_LABEL (page->load_label), 0.0);
  gtk_box_pack_start (GTK_BOX (page->load_box), page->load_spinner, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (page->load_box), page->load_label, TRUE, TRUE, 0);
  /* one row (user, 2026-12-26): the two check boxes, the CPU/GPU switch and
   * what the synthesizer is busy with ("Loading the voice…",
   * "Synthesizing…").  The switch is always as high as this row, so the
   * window keeps its height when the text comes and goes.  It starts under
   * the labels: under the menus there is no room left for that text */
  hbox = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
  gtk_box_pack_start (GTK_BOX (hbox), page->preload_check, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (hbox), page->keep_check, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (hbox), page->gpu_box, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (hbox), page->load_box, TRUE, TRUE, 0);
  gtk_grid_attach (GTK_GRID (grid), hbox, 0, 4, 3, 1);
  /* First start: the synthesizer chosen for the desktop's language is kept
   * loaded (the check box on); every other one is off until the user turns
   * it on, for one used often next to the main one */
  if (first_start)
    {
      gchar *module = speech_page_get_module (page);
      gchar *key = module != NULL ? speech_page_module_key (module, "Preload") : NULL;

      if (key != NULL && speechd_module_has_option (module, key))
        {
          gchar *idle_key = speech_page_module_key (module, "IdleTimeout");
          gchar *wanted = speech_page_preload_value (page, module);

          if (wanted != NULL)
            {
              speech_page_set_module_option (page, module, key, wanted);
              speech_page_set_module_option (page, module, idle_key, "0");
            }
          g_free (wanted);
          g_free (idle_key);
        }
      g_free (key);
      g_free (module);
    }
  /* a synthesizer left unused by an older version or by hand */
  speech_page_park_preloads (page);
  speech_page_sync_preload (page);
  g_signal_connect (page->preload_check, "toggled",
                    G_CALLBACK (speech_page_preload_toggled), page);
  g_signal_connect (page->keep_check, "toggled",
                    G_CALLBACK (speech_page_keep_toggled), page);
  speech_page_sync_gpu (page);
  g_signal_connect (page->gpu_switch, "notify::active",
                    G_CALLBACK (speech_page_gpu_toggled), page);
  speech_page_watch_load_state (page);
  speech_page_show_load_state (page);

  /* rate, pitch, volume: a column right of language, synthesizer, voice */
  page->rate_spin = speech_page_bind_percent (page, "DefaultRate", 0);
  speech_page_grid_add_percent (grid, 0, _("_Rate:"), page->rate_spin,
                                _("Slower"), _("Faster"));
  page->pitch_spin = speech_page_bind_percent (page, "DefaultPitch", 0);
  speech_page_grid_add_percent (grid, 1, _("_Pitch:"), page->pitch_spin,
                                _("Lower"), _("Higher"));
  page->volume_spin = speech_page_bind_percent (page, "DefaultVolume", 0);
  speech_page_grid_add_percent (grid, 2, _("_Volume:"), page->volume_spin,
                                _("Quieter"), _("Louder"));

  /* Reading */
  grid = speech_page_frame_new (box, _("Reading"));

  page->punctuation_combo =
    speech_page_combo_new (punctuation_modes, G_N_ELEMENTS (punctuation_modes));
  speech_page_bind_choice (page, page->punctuation_combo,
                           "DefaultPunctuationMode", punctuation_modes,
                           G_N_ELEMENTS (punctuation_modes), "none");

  page->capital_combo =
    speech_page_combo_new (capital_modes, G_N_ELEMENTS (capital_modes));
  /* short entries: punctuation and capital letters share one row, in the
   * width of the menus below (user, 2026-12-21) */
  {
    GtkWidget *label = gtk_label_new_with_mnemonic (_("P_unctuation:"));
    GtkWidget *cap_label = gtk_label_new_with_mnemonic (_("_Capital letters:"));
    GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);

    gtk_label_set_xalign (GTK_LABEL (label), 0.0);
    gtk_label_set_mnemonic_widget (GTK_LABEL (label), page->punctuation_combo);
    gtk_size_group_add_widget (label_size_group, label);
    gtk_label_set_mnemonic_widget (GTK_LABEL (cap_label), page->capital_combo);
    gtk_widget_set_margin_start (cap_label, 6);
    speech_page_ellipsize_combo (page->punctuation_combo);
    speech_page_ellipsize_combo (page->capital_combo);
    gtk_widget_set_hexpand (page->punctuation_combo, TRUE);
    gtk_widget_set_hexpand (page->capital_combo, TRUE);
    gtk_box_pack_start (GTK_BOX (row), page->punctuation_combo, TRUE, TRUE, 0);
    gtk_box_pack_start (GTK_BOX (row), cap_label, FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (row), page->capital_combo, TRUE, TRUE, 0);
    gtk_grid_attach (GTK_GRID (grid), label, 0, 0, 1, 1);
    gtk_grid_attach (GTK_GRID (grid), row, 1, 0, 1, 1);
  }
  speech_page_bind_choice (page, page->capital_combo,
                           "DefaultCapLetRecognition", capital_modes,
                           G_N_ELEMENTS (capital_modes), "none");

  /* the stress of Russian homographs, by the synthesizer's .conf */
  page->homographs_combo = gtk_combo_box_text_new ();
  page->homographs_label = gtk_label_new_with_mnemonic (_("_Homographs:"));
  gtk_label_set_xalign (GTK_LABEL (page->homographs_label), 0.0);
  gtk_size_group_add_widget (label_size_group, page->homographs_label);
  gtk_label_set_mnemonic_widget (GTK_LABEL (page->homographs_label), page->homographs_combo);
  gtk_grid_attach (GTK_GRID (grid), page->homographs_label, 0, 2, 1, 1);
  speech_page_ellipsize_combo (page->homographs_combo);
  gtk_widget_set_hexpand (page->homographs_combo, TRUE);
  gtk_widget_set_no_show_all (page->homographs_label, TRUE);
  gtk_widget_set_no_show_all (page->homographs_combo, TRUE);
  g_signal_connect (page->homographs_combo, "changed",
                    G_CALLBACK (speech_page_homographs_changed), page);
  /* the download of a RUAccent model: progress under the combo */
  page->homographs_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  page->homographs_bar = gtk_progress_bar_new ();
  gtk_widget_set_hexpand (page->homographs_bar, TRUE);
  gtk_widget_set_valign (page->homographs_bar, GTK_ALIGN_CENTER);
  gtk_box_pack_start (GTK_BOX (page->homographs_box), page->homographs_bar, TRUE, TRUE, 0);
  page->homographs_status = gtk_label_new ("");
  gtk_label_set_xalign (GTK_LABEL (page->homographs_status), 0.0);
  gtk_label_set_ellipsize (GTK_LABEL (page->homographs_status), PANGO_ELLIPSIZE_END);
  gtk_box_pack_start (GTK_BOX (page->homographs_box), page->homographs_status, FALSE, FALSE, 0);
  page->homographs_cancel = gtk_button_new_with_mnemonic (_("Cancel"));
  gtk_box_pack_start (GTK_BOX (page->homographs_box), page->homographs_cancel, FALSE, FALSE, 0);
  gtk_widget_set_no_show_all (page->homographs_box, TRUE);
  gtk_grid_attach (GTK_GRID (grid), page->homographs_box, 1, 4, 1, 1);
  g_signal_connect (page->homographs_cancel, "clicked",
                    G_CALLBACK (speech_page_homographs_cancel), page);

  /* the normalizer of Russian text, by the synthesizer's .conf */
  page->normalizer_combo = gtk_combo_box_text_new ();
  page->normalizer_label = gtk_label_new_with_mnemonic (_("_Normalizer:"));
  gtk_label_set_mnemonic_widget (GTK_LABEL (page->normalizer_label), page->normalizer_combo);
  speech_page_ellipsize_combo (page->normalizer_combo);
  gtk_widget_set_hexpand (page->normalizer_combo, TRUE);
  /* homographs and normalizer share one row, like punctuation and
   * capital letters (user, 2026-12-21) */
  {
    GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);

    gtk_widget_set_margin_start (page->normalizer_label, 6);
    gtk_box_pack_start (GTK_BOX (row), page->homographs_combo, TRUE, TRUE, 0);
    gtk_box_pack_start (GTK_BOX (row), page->normalizer_label, FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (row), page->normalizer_combo, TRUE, TRUE, 0);
    gtk_widget_set_no_show_all (row, TRUE);
    page->norm_row = row;
    gtk_grid_attach (GTK_GRID (grid), row, 1, 2, 1, 1);
  }
  gtk_widget_set_no_show_all (page->normalizer_label, TRUE);
  gtk_widget_set_no_show_all (page->normalizer_combo, TRUE);
  g_signal_connect (page->normalizer_combo, "changed",
                    G_CALLBACK (speech_page_normalizer_changed), page);

  /* Test */
  grid = speech_page_frame_new (box, _("Test"));

  page->test_grid = grid;

  /* the text where the combos are, the buttons below rate, pitch, volume;
   * one line that grows with the text up to TEST_MAX_LINES, then scrolls
   * (speech_page_fit_test_text) */
  page->test_view = gtk_text_view_new ();
  gtk_text_view_set_wrap_mode (GTK_TEXT_VIEW (page->test_view), GTK_WRAP_WORD_CHAR);
  gtk_text_view_set_accepts_tab (GTK_TEXT_VIEW (page->test_view), FALSE);
  gtk_text_view_set_left_margin (GTK_TEXT_VIEW (page->test_view), 6);
  gtk_text_view_set_right_margin (GTK_TEXT_VIEW (page->test_view), 6);
  gtk_text_view_set_top_margin (GTK_TEXT_VIEW (page->test_view), 4);
  gtk_text_view_set_bottom_margin (GTK_TEXT_VIEW (page->test_view), 4);
  gtk_text_buffer_set_text (gtk_text_view_get_buffer (GTK_TEXT_VIEW (page->test_view)),
                            _("This is how your computer speaks."), -1);
  value = speechd_config_get (page->config, "DefaultLanguage");
  page->test_text = _("This is how your computer speaks.");
  if (value != NULL && *value != '\0')
    speech_page_update_test_text (page, value);
  g_free (value);
  gtk_widget_set_tooltip_text (page->test_view,
                               _("Ctrl+Enter speaks the text. Most Russian voices "
                                 "take \"+\" before a vowel as its stress: зам+ок."));
  g_signal_connect (page->test_view, "key-press-event",
                    G_CALLBACK (speech_page_test_key_press), page);
  page->undo_stack = g_ptr_array_new_with_free_func (g_free);
  page->redo_stack = g_ptr_array_new_with_free_func (g_free);
  {
    GtkTextBuffer *tb = gtk_text_view_get_buffer (GTK_TEXT_VIEW (page->test_view));

    g_signal_connect (tb, "begin-user-action",
                      G_CALLBACK (speech_page_undo_begin), page);
    g_signal_connect (tb, "end-user-action",
                      G_CALLBACK (speech_page_undo_end), page);
  }

  scrolled = gtk_scrolled_window_new (NULL, NULL);
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scrolled),
                                  GTK_POLICY_NEVER, GTK_POLICY_NEVER);
  gtk_scrolled_window_set_shadow_type (GTK_SCROLLED_WINDOW (scrolled), GTK_SHADOW_IN);
  gtk_container_add (GTK_CONTAINER (scrolled), page->test_view);
  g_signal_connect_swapped (gtk_text_view_get_buffer (GTK_TEXT_VIEW (page->test_view)),
                            "changed", G_CALLBACK (speech_page_queue_fit), page);
  g_signal_connect (page->test_view, "size-allocate",
                    G_CALLBACK (speech_page_test_view_allocated), page);

  label = gtk_label_new_with_mnemonic (_("Te_xt:"));
  gtk_label_set_xalign (GTK_LABEL (label), 0.0);
  /* level with the first line, not with the middle of a tall field */
  gtk_widget_set_valign (label, GTK_ALIGN_START);
  gtk_widget_set_margin_top (label, 5);
  gtk_size_group_add_widget (label_size_group, label);
  gtk_label_set_mnemonic_widget (GTK_LABEL (label), page->test_view);
  gtk_grid_attach (GTK_GRID (grid), label, 0, 0, 1, 1);
  /* the combos decide the width, not the text */
  gtk_widget_set_halign (scrolled, GTK_ALIGN_FILL);
  gtk_widget_set_hexpand (scrolled, TRUE);
  gtk_size_group_add_widget (combo_size_group, scrolled);
  gtk_grid_attach (GTK_GRID (grid), scrolled, 1, 0, 1, 1);

  /* text normalization (numbers, stress, ...) is always on: the modules
   * do it unless their configuration says "no", for debugging */
  GtkWidget *copy_row;

  page->copy_check =
    gtk_check_button_new_with_mnemonic (_("Save to _file:"));
  gtk_widget_set_tooltip_text (page->copy_check,
                               _("For debugging: while it speaks, the selected "
                                 "synthesizer also writes each message to "
                                 "output1.wav, output2.wav and so on in the "
                                 "folder below, and the text the voice got, "
                                 "after numbers and stress, to output1.txt "
                                 "and so on."));
  gtk_widget_set_no_show_all (page->copy_check, TRUE);
  /* the check box, the path and "Browse" in one row, right under the text
   * it saves (user, 2026-12-26) */
  copy_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_box_pack_start (GTK_BOX (copy_row), page->copy_check, FALSE, FALSE, 0);
  gtk_widget_set_no_show_all (copy_row, TRUE);
  gtk_widget_show (copy_row);
  gtk_grid_attach (GTK_GRID (grid), copy_row, 1, 1, 2, 1);
  g_signal_connect (page->copy_check, "toggled",
                    G_CALLBACK (speech_page_copy_toggled), page);
  {
    GtkWidget *browse;

    page->copy_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
    page->copy_entry = gtk_entry_new ();
    gtk_entry_set_text (GTK_ENTRY (page->copy_entry), COPY_DEFAULT_DIR);
    gtk_entry_set_width_chars (GTK_ENTRY (page->copy_entry), 24);
    gtk_widget_set_tooltip_text (page->copy_entry,
                                 _("A full path or ~/...; the folder is created "
                                   "when needed. Enter or leaving the field saves it."));
    gtk_box_pack_start (GTK_BOX (page->copy_box), page->copy_entry, TRUE, TRUE, 0);
    browse = gtk_button_new_with_mnemonic (_("_Browse…"));
    gtk_box_pack_start (GTK_BOX (page->copy_box), browse, FALSE, FALSE, 0);
    gtk_widget_show_all (page->copy_box);
    gtk_widget_set_no_show_all (page->copy_box, TRUE);
    /* the path takes the free width, so "Browse" ends at the right edge */
    gtk_box_pack_start (GTK_BOX (copy_row), page->copy_box, TRUE, TRUE, 0);
    g_signal_connect (page->copy_entry, "activate",
                      G_CALLBACK (speech_page_copy_entry_activate), page);
    g_signal_connect (page->copy_entry, "focus-out-event",
                      G_CALLBACK (speech_page_copy_entry_focus_out), page);
    g_signal_connect (browse, "clicked", G_CALLBACK (speech_page_copy_browse), page);
  }
  speech_page_sync_text_options (page);

  /* the audio output is rarely changed: no row of its own, it stands in
   * the row of Close (user, 2026-12-26) */
  {
    GtkSizeGroup *height = gtk_size_group_new (GTK_SIZE_GROUP_VERTICAL);
    GtkWidget    *output_label = gtk_label_new_with_mnemonic (_("_Output:"));

    page->audio_combo =
      speech_page_combo_new (audio_methods, G_N_ELEMENTS (audio_methods));
    speech_page_bind_choice (page, page->audio_combo, "AudioOutputMethod",
                             audio_methods, G_N_ELEMENTS (audio_methods), "");
    gtk_label_set_xalign (GTK_LABEL (output_label), 0.0);
    gtk_label_set_mnemonic_widget (GTK_LABEL (output_label), page->audio_combo);
    gtk_size_group_add_widget (label_size_group, output_label);
    GtkWidget *bottom = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);

    page->bottom_box = bottom;

    gtk_box_pack_start (GTK_BOX (bottom), page->audio_combo, FALSE, FALSE, 0);
    gtk_size_group_add_widget (height, bottom);
    gtk_size_group_add_widget (height, output_label);
    g_object_unref (height);
    gtk_grid_attach (GTK_GRID (grid), output_label, 0, 2, 1, 1);
    gtk_grid_attach (GTK_GRID (grid), bottom, 1, 2, 2, 1);
  }

  hbox = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_box_set_homogeneous (GTK_BOX (hbox), TRUE);
  gtk_widget_set_margin_start (hbox, 12);
  gtk_size_group_add_widget (right_size_group, hbox);
  gtk_widget_set_valign (hbox, GTK_ALIGN_START);
  gtk_grid_attach (GTK_GRID (grid), hbox, 2, 0, 1, 1);

  button = gtk_button_new_with_mnemonic (_("_Speak"));
  page->speak_button = button;
  speech_page_show_load_state (page);
  g_signal_connect (button, "clicked",
                    G_CALLBACK (speech_page_test_clicked), page);
  gtk_box_pack_start (GTK_BOX (hbox), button, TRUE, TRUE, 0);

  button = gtk_button_new_with_mnemonic (_("S_top"));
  g_signal_connect (button, "clicked",
                    G_CALLBACK (speech_page_stop_clicked), page);
  gtk_box_pack_start (GTK_BOX (hbox), button, TRUE, TRUE, 0);
  page->stop_button = button;

  page->updating = FALSE;

  return box;
}
