/*
 * SilkTex - Modern LaTeX Editor
 * Copyright (C) 2026 Bela Georg Barthelmes
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "editor.h"
#include "editor-view.h"
#include "style-schemes.h"
#include "configfile.h"
#include "constants.h"
#include "i18n.h"
#include <glib/gstdio.h>
#include <errno.h>

struct _SilktexEditor {
    GObject parent_instance;

    GtkSourceView *view;
    GtkSourceBuffer *buffer;
    GtkSourceStyleSchemeManager *style_manager;

    char *filename;
    char *workfile;
    char *pdffile;
    char *workdir;
    char *etag; /* of filename when it was last loaded or saved; NULL to skip the check */

    GtkTextTag *error_tag;
    GtkTextTag *search_tag;

    char *search_term;
    gboolean search_backwards;
    gboolean search_whole_word;
    gboolean search_match_case;

    char  *font_family;
    double base_font_size_pt;
};

/* Shared zoom delta across all editor instances — zooming is always global. */
static int font_zoom_delta = 0;

/* One font rule for all editors: they share the style class and the settings. */
static GtkCssProvider *font_css_provider = NULL;

G_DEFINE_FINAL_TYPE (SilktexEditor, silktex_editor, G_TYPE_OBJECT)

    enum { PROP_0, PROP_MODIFIED, N_PROPS };

static GParamSpec *properties[N_PROPS];

enum { SIGNAL_CHANGED, N_SIGNALS };

static guint signals[N_SIGNALS];

static const char style_commands[][3][20] = {{"bold", "\\textbf{", "}"},
                                             {"italic", "\\emph{", "}"},
                                             {"underline", "\\underline{", "}"},
                                             {"left", "\\begin{flushleft}", "\\end{flushleft}"},
                                             {"center", "\\begin{center}", "\\end{center}"},
                                             {"right", "\\begin{flushright}", "\\end{flushright}"}};

static char *silktex_editor_get_tmpdir(void)
{
    if (g_getenv("FLATPAK_ID"))
        return g_build_filename(g_get_home_dir(), ".cache", "silktex", NULL);

    return C_TMPDIR;
}

static void on_buffer_changed(GtkTextBuffer *buffer, gpointer user_data)
{
    SilktexEditor *self = SILKTEX_EDITOR(user_data);
    g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

static void on_buffer_modified_changed(GtkTextBuffer *buffer, gpointer user_data)
{
    g_object_notify_by_pspec(G_OBJECT(user_data), properties[PROP_MODIFIED]);
}

static void silktex_editor_init_workfile(SilktexEditor *self)
{
    /* Each editor compiles in a private directory with a random name (no leading dot —
     * openout_any=p rejects dot-prefixed filenames): simultaneous tabs never collide, not even
     * with the .aux files of \include'd chapters, and nothing TeX wrote is left behind. */
    g_autofree char *tmpdir = silktex_editor_get_tmpdir();
    g_mkdir_with_parents(tmpdir, 0700);

    self->workdir = g_build_filename(tmpdir, "silktex_XXXXXX", NULL);
    if (g_mkdtemp(self->workdir) == NULL) {
        g_warning("Failed to create work directory %s: %s", self->workdir, g_strerror(errno));
        g_clear_pointer(&self->workdir, g_free);
        return;
    }

    g_autofree char *name = g_path_get_basename(self->workdir);
    self->workfile = g_strdup_printf("%s/%s.tex", self->workdir, name);
    self->pdffile = g_strdup_printf("%s/%s.pdf", self->workdir, name);
}

static void remove_directory(const char *path)
{
    GDir *dir = g_dir_open(path, 0, NULL);
    const char *name;
    while (dir != NULL && (name = g_dir_read_name(dir)) != NULL) {
        g_autofree char *child = g_build_filename(path, name, NULL);
        if (g_file_test(child, G_FILE_TEST_IS_DIR) && !g_file_test(child, G_FILE_TEST_IS_SYMLINK))
            remove_directory(child);
        else
            g_unlink(child);
    }
    g_clear_pointer(&dir, g_dir_close);
    g_rmdir(path);
}

static void silktex_editor_cleanup_workfile(SilktexEditor *self)
{
    if (self->workdir) remove_directory(self->workdir);
    g_clear_pointer(&self->workdir, g_free);
    g_clear_pointer(&self->workfile, g_free);
    g_clear_pointer(&self->pdffile, g_free);
}

static void silktex_editor_dispose(GObject *object)
{
    SilktexEditor *self = SILKTEX_EDITOR(object);

    if (self->buffer) g_signal_handlers_disconnect_by_data(self->buffer, self);
    g_clear_object(&self->buffer);
    g_clear_object(&self->view);
    g_clear_object(&self->error_tag);
    g_clear_object(&self->search_tag);
    g_clear_pointer(&self->filename, g_free);
    g_clear_pointer(&self->search_term, g_free);
    g_clear_pointer(&self->font_family, g_free);
    g_clear_pointer(&self->etag, g_free);

    silktex_editor_cleanup_workfile(self);

    G_OBJECT_CLASS(silktex_editor_parent_class)->dispose(object);
}

static void silktex_editor_get_property(GObject *object, guint prop_id, GValue *value,
                                        GParamSpec *pspec)
{
    SilktexEditor *self = SILKTEX_EDITOR(object);

    switch (prop_id) {
    case PROP_MODIFIED:
        g_value_set_boolean(value, silktex_editor_get_modified(self));
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
    }
}

static void silktex_editor_class_init(SilktexEditorClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = silktex_editor_dispose;
    object_class->get_property = silktex_editor_get_property;

    properties[PROP_MODIFIED] =
        g_param_spec_boolean("modified", NULL, NULL, FALSE, G_PARAM_READABLE);

    g_object_class_install_properties(object_class, N_PROPS, properties);

    signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
                                           0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static gboolean on_scroll(GtkEventControllerScroll *ctrl, double dx, double dy, gpointer ud)
{
    GtkWidget *view = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(ctrl));
    GdkModifierType state = gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(ctrl));
    if (!(state & GDK_SHIFT_MASK)) return GDK_EVENT_PROPAGATE;

    GtkAdjustment *hadj = gtk_scrollable_get_hadjustment(GTK_SCROLLABLE(view));
    if (!hadj) return GDK_EVENT_PROPAGATE;

    double step  = gtk_adjustment_get_step_increment(hadj);
    double upper = gtk_adjustment_get_upper(hadj);
    double page  = gtk_adjustment_get_page_size(hadj);
    double val   = CLAMP(gtk_adjustment_get_value(hadj) + dy * step * 3, 0.0, upper - page);
    gtk_adjustment_set_value(hadj, val);
    return GDK_EVENT_STOP;
}

static void silktex_editor_init(SilktexEditor *self)
{
    GtkSourceLanguageManager *lm = gtk_source_language_manager_get_default();
    GtkSourceLanguage *lang = gtk_source_language_manager_get_language(lm, "latex");

    self->buffer = gtk_source_buffer_new_with_language(lang);
    gtk_source_buffer_set_highlight_matching_brackets(self->buffer, TRUE);
    self->view = g_object_ref_sink(GTK_SOURCE_VIEW(silktex_editor_view_new(self->buffer)));
    self->style_manager = gtk_source_style_scheme_manager_get_default();

    gtk_source_view_set_show_line_numbers(self->view, TRUE);
    gtk_source_view_set_highlight_current_line(self->view, TRUE);
    gtk_source_view_set_auto_indent(self->view, TRUE);
    gtk_source_view_set_tab_width(self->view, 4);
    gtk_source_view_set_insert_spaces_instead_of_tabs(self->view, FALSE);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(self->view), TRUE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(self->view), GTK_WRAP_WORD_CHAR);
    gtk_widget_set_vexpand(GTK_WIDGET(self->view), TRUE);
    gtk_widget_set_hexpand(GTK_WIDGET(self->view), TRUE);

    gtk_widget_add_css_class(GTK_WIDGET(self->view), "silktex-editor");

    GtkEventControllerScroll *scroll_ctrl = GTK_EVENT_CONTROLLER_SCROLL(
        gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL));
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(scroll_ctrl), GTK_PHASE_CAPTURE);
    gtk_widget_add_controller(GTK_WIDGET(self->view), GTK_EVENT_CONTROLLER(scroll_ctrl));
    g_signal_connect(scroll_ctrl, "scroll", G_CALLBACK(on_scroll), NULL);

    GtkSourceStyleScheme *scheme =
        gtk_source_style_scheme_manager_get_scheme(self->style_manager, "Adwaita");
    if (scheme != NULL) {
        gtk_source_buffer_set_style_scheme(self->buffer, scheme);
    }

    GtkTextTagTable *tag_table = gtk_text_buffer_get_tag_table(GTK_TEXT_BUFFER(self->buffer));
    self->error_tag = gtk_text_tag_new("error");
    self->search_tag = gtk_text_tag_new("search");
    g_object_set(self->error_tag, "background", "red", "foreground", "white", NULL);
    g_object_set(self->search_tag, "background", "yellow", "foreground", "black", NULL);
    gtk_text_tag_table_add(tag_table, self->error_tag);
    gtk_text_tag_table_add(tag_table, self->search_tag);

    g_signal_connect(self->buffer, "changed", G_CALLBACK(on_buffer_changed), self);
    g_signal_connect(self->buffer, "modified-changed", G_CALLBACK(on_buffer_modified_changed),
                     self);

    silktex_editor_init_workfile(self);
}

SilktexEditor *silktex_editor_new(void)
{
    return g_object_new(SILKTEX_TYPE_EDITOR, NULL);
}

GtkWidget *silktex_editor_get_view(SilktexEditor *self)
{
    g_return_val_if_fail(SILKTEX_IS_EDITOR(self), NULL);
    return GTK_WIDGET(self->view);
}

GtkSourceBuffer *silktex_editor_get_buffer(SilktexEditor *self)
{
    g_return_val_if_fail(SILKTEX_IS_EDITOR(self), NULL);
    return self->buffer;
}

void silktex_editor_set_filename(SilktexEditor *self, const char *filename)
{
    g_return_if_fail(SILKTEX_IS_EDITOR(self));

    g_free(self->filename);
    self->filename = g_strdup(filename);
    silktex_editor_ignore_disk_changes(self);
}

const char *silktex_editor_get_filename(SilktexEditor *self)
{
    g_return_val_if_fail(SILKTEX_IS_EDITOR(self), NULL);
    return self->filename;
}

char *silktex_editor_get_basename(SilktexEditor *self)
{
    g_return_val_if_fail(SILKTEX_IS_EDITOR(self), NULL);

    if (self->filename != NULL) {
        return g_path_get_basename(self->filename);
    }
    return g_strdup(_("Untitled"));
}

gboolean silktex_editor_load_file(SilktexEditor *self, GFile *file, GError **error)
{
    g_return_val_if_fail(SILKTEX_IS_EDITOR(self), FALSE);
    g_return_val_if_fail(G_IS_FILE(file), FALSE);

    g_autofree char *path = g_file_get_path(file);
    g_autofree char *contents = NULL;
    g_autofree char *etag = NULL;
    gsize length = 0;

    if (!g_file_load_contents(file, NULL, &contents, &length, &etag, error)) return FALSE;

    if (!g_utf8_validate(contents, length, NULL)) {
        g_autofree char *name = g_file_get_parse_name(file);
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                    _("%s is not UTF-8 encoded text. Convert it to UTF-8 to open it."), name);
        return FALSE;
    }

    /* Keep cursor and build files when the same document is only read again. */
    gboolean reload = path != NULL && g_strcmp0(path, self->filename) == 0;
    int line = reload ? silktex_editor_get_cursor_line(self) : 0;
    if (!reload) {
        silktex_editor_cleanup_workfile(self);
        silktex_editor_init_workfile(self);
    }

    silktex_editor_set_filename(self, path);
    self->etag = g_steal_pointer(&etag);

    silktex_editor_set_text(self, contents, (gssize)length);
    gtk_text_buffer_set_modified(GTK_TEXT_BUFFER(self->buffer), FALSE);
    if (line > 0) silktex_editor_goto_line(self, line);

    return TRUE;
}

gboolean silktex_editor_save_file(SilktexEditor *self, GFile *file, GError **error)
{
    g_return_val_if_fail(SILKTEX_IS_EDITOR(self), FALSE);
    g_return_val_if_fail(G_IS_FILE(file), FALSE);

    g_autofree char *text = silktex_editor_get_text(self);
    g_autofree char *path = g_file_get_path(file);
    g_autofree char *new_etag = NULL;

    /* For any other target than our own file, the file dialog has asked about overwriting. */
    const char *etag = g_strcmp0(path, self->filename) == 0 ? self->etag : NULL;

    if (!g_file_replace_contents(file, text, strlen(text), etag, FALSE, G_FILE_CREATE_NONE,
                                 &new_etag, NULL, error))
        return FALSE;

    silktex_editor_set_filename(self, path);
    self->etag = g_steal_pointer(&new_etag);
    gtk_text_buffer_set_modified(GTK_TEXT_BUFFER(self->buffer), FALSE);

    return TRUE;
}

void silktex_editor_ignore_disk_changes(SilktexEditor *self)
{
    g_return_if_fail(SILKTEX_IS_EDITOR(self));
    g_clear_pointer(&self->etag, g_free);
}

void silktex_editor_set_text(SilktexEditor *self, const char *text, gssize len)
{
    g_return_if_fail(SILKTEX_IS_EDITOR(self));

    gtk_text_buffer_set_text(GTK_TEXT_BUFFER(self->buffer), text, (int)len);

    GtkTextIter start;
    gtk_text_buffer_get_start_iter(GTK_TEXT_BUFFER(self->buffer), &start);
    gtk_text_buffer_place_cursor(GTK_TEXT_BUFFER(self->buffer), &start);
}

char *silktex_editor_get_text(SilktexEditor *self)
{
    g_return_val_if_fail(SILKTEX_IS_EDITOR(self), NULL);

    GtkTextIter start, end;
    gtk_text_buffer_get_bounds(GTK_TEXT_BUFFER(self->buffer), &start, &end);
    return gtk_text_iter_get_text(&start, &end);
}

gboolean silktex_editor_get_modified(SilktexEditor *self)
{
    g_return_val_if_fail(SILKTEX_IS_EDITOR(self), FALSE);
    return gtk_text_buffer_get_modified(GTK_TEXT_BUFFER(self->buffer));
}

void silktex_editor_set_modified(SilktexEditor *self, gboolean modified)
{
    g_return_if_fail(SILKTEX_IS_EDITOR(self));
    gtk_text_buffer_set_modified(GTK_TEXT_BUFFER(self->buffer), modified);
}

void silktex_editor_undo(SilktexEditor *self)
{
    g_return_if_fail(SILKTEX_IS_EDITOR(self));
    gtk_text_buffer_undo(GTK_TEXT_BUFFER(self->buffer));
    silktex_editor_scroll_to_cursor(self);
}

void silktex_editor_redo(SilktexEditor *self)
{
    g_return_if_fail(SILKTEX_IS_EDITOR(self));
    gtk_text_buffer_redo(GTK_TEXT_BUFFER(self->buffer));
    silktex_editor_scroll_to_cursor(self);
}

gboolean silktex_editor_can_undo(SilktexEditor *self)
{
    g_return_val_if_fail(SILKTEX_IS_EDITOR(self), FALSE);
    return gtk_text_buffer_get_can_undo(GTK_TEXT_BUFFER(self->buffer));
}

gboolean silktex_editor_can_redo(SilktexEditor *self)
{
    g_return_val_if_fail(SILKTEX_IS_EDITOR(self), FALSE);
    return gtk_text_buffer_get_can_redo(GTK_TEXT_BUFFER(self->buffer));
}

void silktex_editor_set_style_scheme(SilktexEditor *self, const char *scheme_id)
{
    g_return_if_fail(SILKTEX_IS_EDITOR(self));
    if (scheme_id == NULL || !*scheme_id) return;

    silktex_init_style_scheme_paths();

    GtkSourceStyleScheme *scheme =
        gtk_source_style_scheme_manager_get_scheme(self->style_manager, scheme_id);
    if (scheme == NULL)
        scheme = gtk_source_style_scheme_manager_get_scheme(self->style_manager,
                                                            silktex_resolved_style_scheme_id());
    if (scheme == NULL)
        scheme = gtk_source_style_scheme_manager_get_scheme(self->style_manager, "Adwaita-dark");
    if (scheme == NULL)
        scheme = gtk_source_style_scheme_manager_get_scheme(self->style_manager, "Adwaita");
    if (scheme != NULL) gtk_source_buffer_set_style_scheme(self->buffer, scheme);
}

static void editor_apply_font_css(SilktexEditor *self)
{
    double base = self->base_font_size_pt > 0 ? self->base_font_size_pt
                                              : (font_zoom_delta != 0 ? 11.0 : 0.0);
    /* Do not count zoom steps below the minimum size: zooming back in would seem dead. */
    if (base > 0) font_zoom_delta = MAX(font_zoom_delta, (int)(6.0 - base));
    GString *s = g_string_new(".silktex-editor {");
    if (self->font_family && *self->font_family)
        g_string_append_printf(s, " font-family: \"%s\";", self->font_family);
    if (base > 0) {
        double size = MAX(6.0, base + font_zoom_delta);
        g_string_append_printf(s, " font-size: %.2fpt;", size);
    }
    g_string_append(s, " }");
    g_autofree char *css = g_string_free(s, FALSE);
    if (font_css_provider == NULL) {
        font_css_provider = gtk_css_provider_new();
        gtk_style_context_add_provider_for_display(gdk_display_get_default(),
                                                   GTK_STYLE_PROVIDER(font_css_provider),
                                                   GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    }
    gtk_css_provider_load_from_string(font_css_provider, css);
}

void silktex_editor_set_font(SilktexEditor *self, const char *font_desc)
{
    g_return_if_fail(SILKTEX_IS_EDITOR(self));
    g_clear_pointer(&self->font_family, g_free);
    self->base_font_size_pt = 0;

    if (font_desc && *font_desc) {
        PangoFontDescription *pfd = pango_font_description_from_string(font_desc);
        const char *family = pango_font_description_get_family(pfd);
        if (family) self->font_family = g_strdup(family);
        int size_pango = pango_font_description_get_size(pfd);
        if (size_pango > 0)
            self->base_font_size_pt = (double)size_pango / PANGO_SCALE;
        pango_font_description_free(pfd);
    }
    editor_apply_font_css(self);
}

void silktex_editor_zoom_in(SilktexEditor *self)
{
    g_return_if_fail(SILKTEX_IS_EDITOR(self));
    font_zoom_delta++;
    editor_apply_font_css(self);
}

void silktex_editor_zoom_out(SilktexEditor *self)
{
    g_return_if_fail(SILKTEX_IS_EDITOR(self));
    font_zoom_delta--;
    editor_apply_font_css(self);
}

void silktex_editor_zoom_reset(SilktexEditor *self)
{
    g_return_if_fail(SILKTEX_IS_EDITOR(self));
    font_zoom_delta = 0;
    editor_apply_font_css(self);
}

void silktex_editor_scroll_to_line(SilktexEditor *self, int line)
{
    g_return_if_fail(SILKTEX_IS_EDITOR(self));

    GtkTextIter iter;
    gtk_text_buffer_get_iter_at_line(GTK_TEXT_BUFFER(self->buffer), &iter, line);
    gtk_text_buffer_place_cursor(GTK_TEXT_BUFFER(self->buffer), &iter);
    silktex_editor_scroll_to_cursor(self);
}

void silktex_editor_scroll_to_cursor(SilktexEditor *self)
{
    g_return_if_fail(SILKTEX_IS_EDITOR(self));

    GtkTextMark *mark = gtk_text_buffer_get_insert(GTK_TEXT_BUFFER(self->buffer));
    gtk_text_view_scroll_to_mark(GTK_TEXT_VIEW(self->view), mark, 0.25, FALSE, 0.0, 0.0);
}

void silktex_editor_apply_textstyle(SilktexEditor *self, const char *style_type)
{
    g_return_if_fail(SILKTEX_IS_EDITOR(self));

    GtkTextIter start, end;
    gboolean has_selection =
        gtk_text_buffer_get_selection_bounds(GTK_TEXT_BUFFER(self->buffer), &start, &end);

    int selected = -1;
    int num_styles = G_N_ELEMENTS(style_commands);
    for (int i = 0; i < num_styles; i++) {
        if (g_strcmp0(style_commands[i][0], style_type) == 0) {
            selected = i;
            break;
        }
    }

    if (selected < 0) return;

    g_autofree char *selected_text = gtk_text_iter_get_text(&start, &end);
    g_autofree char *new_text = g_strdup_printf("%s%s%s", style_commands[selected][1],
                                                selected_text, style_commands[selected][2]);

    gtk_text_buffer_begin_user_action(GTK_TEXT_BUFFER(self->buffer));
    gtk_text_buffer_delete(GTK_TEXT_BUFFER(self->buffer), &start, &end);
    gtk_text_buffer_insert(GTK_TEXT_BUFFER(self->buffer), &start, new_text, -1);
    gtk_text_buffer_end_user_action(GTK_TEXT_BUFFER(self->buffer));

    /* Without a selection, leave the cursor between the braces to type the styled text. */
    if (!has_selection) {
        gtk_text_iter_backward_chars(&start, (int)strlen(style_commands[selected][2]));
        gtk_text_buffer_place_cursor(GTK_TEXT_BUFFER(self->buffer), &start);
    }
}

static gboolean preamble_loads_package(const GtkTextIter *start, const GtkTextIter *end,
                                       const char *package)
{
    g_autofree char *preamble = gtk_text_iter_get_text(start, end);
    g_autofree char *name = g_regex_escape_string(package, -1);
    g_autofree char *pattern = g_strdup_printf(
        "^[^%%\\n]*\\\\usepackage\\s*(\\[[^]]*\\])?\\s*\\{([^}]*,)?\\s*%s\\s*[,}]", name);
    return g_regex_match_simple(pattern, preamble, G_REGEX_MULTILINE, 0);
}

void silktex_editor_insert_package(SilktexEditor *self, const char *package, const char *options)
{
    g_return_if_fail(SILKTEX_IS_EDITOR(self));

    g_autofree char *pkg_str = NULL;
    if (options == NULL) {
        pkg_str = g_strdup_printf("\\usepackage{%s}\n", package);
    } else {
        pkg_str = g_strdup_printf("\\usepackage[%s]{%s}\n", options, package);
    }

    GtkTextIter start, mstart, mend;
    gtk_text_buffer_get_start_iter(GTK_TEXT_BUFFER(self->buffer), &start);

    if (gtk_text_iter_forward_search(&start, "\\begin{document}", 0, &mstart, &mend, NULL)) {
        if (preamble_loads_package(&start, &mstart, package)) return;
        gtk_text_buffer_begin_user_action(GTK_TEXT_BUFFER(self->buffer));
        gtk_text_buffer_insert(GTK_TEXT_BUFFER(self->buffer), &mstart, pkg_str, -1);
        gtk_text_buffer_end_user_action(GTK_TEXT_BUFFER(self->buffer));
    }
}

/* gtk_text_iter_starts_word() alone would never accept a term like "\section", because the
 * backslash does not start a word. */
static gboolean is_whole_word(const GtkTextIter *start, const GtkTextIter *end)
{
    return (!gtk_text_iter_inside_word(start) || gtk_text_iter_starts_word(start)) &&
           (!gtk_text_iter_inside_word(end) || gtk_text_iter_starts_word(end));
}

/* Select the first match from @from on; if there is none, start over from the other end. */
static gboolean search_from(SilktexEditor *self, GtkTextIter from, gboolean go_back)
{
    if (self->search_term == NULL || !*self->search_term) return FALSE;

    GtkTextSearchFlags flags = 0;
    if (!self->search_match_case) flags |= GTK_TEXT_SEARCH_CASE_INSENSITIVE;

    for (int pass = 0; pass < 2; pass++) {
        GtkTextIter mstart, mend;
        while (go_back ? gtk_text_iter_backward_search(&from, self->search_term, flags, &mstart,
                                                       &mend, NULL)
                       : gtk_text_iter_forward_search(&from, self->search_term, flags, &mstart,
                                                      &mend, NULL)) {
            if (!self->search_whole_word || is_whole_word(&mstart, &mend)) {
                gtk_text_buffer_select_range(GTK_TEXT_BUFFER(self->buffer), &mstart, &mend);
                silktex_editor_scroll_to_cursor(self);
                return TRUE;
            }
            from = go_back ? mstart : mend;
        }

        if (go_back)
            gtk_text_buffer_get_end_iter(GTK_TEXT_BUFFER(self->buffer), &from);
        else
            gtk_text_buffer_get_start_iter(GTK_TEXT_BUFFER(self->buffer), &from);
    }
    return FALSE;
}

static void set_search_params(SilktexEditor *self, const char *term, gboolean backwards,
                              gboolean whole_word, gboolean match_case)
{
    g_free(self->search_term);
    self->search_term = g_strdup(term);
    self->search_backwards = backwards;
    self->search_whole_word = whole_word;
    self->search_match_case = match_case;
}

gboolean silktex_editor_search(SilktexEditor *self, const char *term, gboolean backwards,
                               gboolean whole_word, gboolean match_case)
{
    g_return_val_if_fail(SILKTEX_IS_EDITOR(self), FALSE);

    set_search_params(self, term, backwards, whole_word, match_case);

    /* Include a match at the current position, so that typing on extends it. */
    GtkTextIter from, end;
    gtk_text_buffer_get_selection_bounds(GTK_TEXT_BUFFER(self->buffer), &from, &end);
    if (backwards && term) gtk_text_iter_forward_chars(&from, (int)g_utf8_strlen(term, -1));

    return search_from(self, from, backwards);
}

gboolean silktex_editor_search_next(SilktexEditor *self, gboolean backwards)
{
    g_return_val_if_fail(SILKTEX_IS_EDITOR(self), FALSE);

    gboolean go_back = self->search_backwards != backwards;

    GtkTextIter start, end;
    gtk_text_buffer_get_selection_bounds(GTK_TEXT_BUFFER(self->buffer), &start, &end);
    return search_from(self, go_back ? start : end, go_back);
}

static gboolean equal_ignoring_case(const char *a, const char *b)
{
    g_autofree char *a_folded = g_utf8_casefold(a, -1);
    g_autofree char *b_folded = g_utf8_casefold(b, -1);
    return strcmp(a_folded, b_folded) == 0;
}

void silktex_editor_replace(SilktexEditor *self, const char *term, const char *replacement,
                            gboolean backwards, gboolean whole_word, gboolean match_case)
{
    g_return_if_fail(SILKTEX_IS_EDITOR(self));

    GtkTextIter start, end;
    if (gtk_text_buffer_get_selection_bounds(GTK_TEXT_BUFFER(self->buffer), &start, &end)) {
        g_autofree char *selected = gtk_text_iter_get_text(&start, &end);
        gboolean matches =
            match_case ? g_strcmp0(selected, term) == 0 : equal_ignoring_case(selected, term);
        if (matches) {
            gtk_text_buffer_begin_user_action(GTK_TEXT_BUFFER(self->buffer));
            gtk_text_buffer_delete(GTK_TEXT_BUFFER(self->buffer), &start, &end);
            gtk_text_buffer_insert(GTK_TEXT_BUFFER(self->buffer), &start, replacement, -1);
            gtk_text_buffer_end_user_action(GTK_TEXT_BUFFER(self->buffer));

            /* Go on after (or before) the replacement, never inside it. */
            if (backwards) {
                gtk_text_iter_backward_chars(&start, (int)g_utf8_strlen(replacement, -1));
                gtk_text_buffer_place_cursor(GTK_TEXT_BUFFER(self->buffer), &start);
            }
            set_search_params(self, term, backwards, whole_word, match_case);
            silktex_editor_search_next(self, FALSE);
            return;
        }
    }

    silktex_editor_search(self, term, backwards, whole_word, match_case);
}

void silktex_editor_replace_all(SilktexEditor *self, const char *term, const char *replacement,
                                gboolean whole_word, gboolean match_case)
{
    g_return_if_fail(SILKTEX_IS_EDITOR(self));

    if (term == NULL || !*term) return;

    GtkTextIter start, mstart, mend;
    gtk_text_buffer_get_start_iter(GTK_TEXT_BUFFER(self->buffer), &start);

    GtkTextSearchFlags flags = 0;
    if (!match_case) {
        flags |= GTK_TEXT_SEARCH_CASE_INSENSITIVE;
    }

    gtk_text_buffer_begin_user_action(GTK_TEXT_BUFFER(self->buffer));
    while (gtk_text_iter_forward_search(&start, term, flags, &mstart, &mend, NULL)) {
        if (!whole_word || is_whole_word(&mstart, &mend)) {
            gtk_text_buffer_delete(GTK_TEXT_BUFFER(self->buffer), &mstart, &mend);
            gtk_text_buffer_insert(GTK_TEXT_BUFFER(self->buffer), &mstart, replacement, -1);
            start = mstart;
        } else {
            start = mend;
        }
    }
    gtk_text_buffer_end_user_action(GTK_TEXT_BUFFER(self->buffer));
}

void silktex_editor_goto_line(SilktexEditor *self, int line)
{
    g_return_if_fail(SILKTEX_IS_EDITOR(self));
    GtkTextIter it;
    gtk_text_buffer_get_iter_at_line(GTK_TEXT_BUFFER(self->buffer), &it, line);
    gtk_text_buffer_place_cursor(GTK_TEXT_BUFFER(self->buffer), &it);
    silktex_editor_scroll_to_cursor(self);
}

int silktex_editor_get_cursor_line(SilktexEditor *self)
{
    g_return_val_if_fail(SILKTEX_IS_EDITOR(self), 0);
    GtkTextIter it;
    GtkTextMark *mark = gtk_text_buffer_get_insert(GTK_TEXT_BUFFER(self->buffer));
    gtk_text_buffer_get_iter_at_mark(GTK_TEXT_BUFFER(self->buffer), &it, mark);
    return gtk_text_iter_get_line(&it);
}

void silktex_editor_apply_settings(SilktexEditor *self)
{
    g_return_if_fail(SILKTEX_IS_EDITOR(self));

    gtk_source_view_set_show_line_numbers(self->view, config_get_boolean("Editor", "line_numbers"));
    gtk_source_view_set_highlight_current_line(self->view,
                                               config_get_boolean("Editor", "highlighting"));
    gtk_source_view_set_auto_indent(self->view, config_get_boolean("Editor", "autoindentation"));
    gtk_source_view_set_insert_spaces_instead_of_tabs(
        self->view, config_get_boolean("Editor", "spaces_instof_tabs"));
    gtk_source_view_set_tab_width(self->view, (guint)config_get_integer("Editor", "tabwidth"));

    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(self->view), GTK_WRAP_WORD_CHAR);

    silktex_editor_set_style_scheme(self, silktex_resolved_style_scheme_id());

    const char *font = config_get_string("Editor", "font");
    if (font && *font) silktex_editor_set_font(self, font);
}

const char *silktex_editor_get_workfile(SilktexEditor *self)
{
    g_return_val_if_fail(SILKTEX_IS_EDITOR(self), NULL);
    return self->workfile;
}

char *silktex_editor_get_source_dir(SilktexEditor *self)
{
    g_return_val_if_fail(SILKTEX_IS_EDITOR(self), NULL);
    if (self->filename != NULL) return g_path_get_dirname(self->filename);
    return silktex_editor_get_tmpdir();
}

const char *silktex_editor_get_pdffile(SilktexEditor *self)
{
    g_return_val_if_fail(SILKTEX_IS_EDITOR(self), NULL);
    return self->pdffile;
}

void silktex_editor_update_workfile(SilktexEditor *self)
{
    g_return_if_fail(SILKTEX_IS_EDITOR(self));

    if (self->workfile == NULL) return;

    g_autofree char *text = silktex_editor_get_text(self);
    GError *error = NULL;

    g_mkdir_with_parents(self->workdir, 0700); /* ~/.cache may be cleared while we run */
    if (!g_file_set_contents_full(self->workfile, text, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600,
                                  &error)) {
        g_warning("Failed to update workfile: %s", error->message);
        g_error_free(error);
    }
}
