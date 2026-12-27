/*
 * SilkTex — tests that need a GTK display (editor, snippets).
 * Skipped (exit code 77) when no display is available.
 */

#include <adwaita.h>
#include <cairo-pdf.h>
#include <glib/gstdio.h>

#include <unistd.h>

#include "../src/compiler.h"
#include "../src/configfile.h"
#include "../src/editor-view.h"
#include "../src/editor.h"
#include "../src/preview.h"
#include "../src/searchbar.h"
#include "../src/snippets.h"
#include "../src/synctex.h"

/* ── snippets.c ──────────────────────────────────────────────────────────── */

/* "env" has a mirrored placeholder, "end" ends with a placeholder. */
static SilktexSnippets *make_snippets(void)
{
    g_autofree char *dir = g_build_filename(g_get_user_config_dir(), "silktex", NULL);
    g_autofree char *path = g_build_filename(dir, "snippets.json", NULL);
    g_mkdir_with_parents(dir, 0700);
    g_assert_true(g_file_set_contents(path,
                                      "{\"e\": {\"prefix\": \"env\", \"body\": \"<$1>$2</$1>\"},"
                                      " \"m\": {\"prefix\": \"end\", \"body\": \"$1 $2 [$1] $3\"}}",
                                      -1, NULL));
    return silktex_snippets_new();
}

static GtkTextBuffer *buffer_of(SilktexEditor *e)
{
    return GTK_TEXT_BUFFER(silktex_editor_get_buffer(e));
}

static void assert_text(SilktexEditor *e, const char *expected)
{
    g_autofree char *text = silktex_editor_get_text(e);
    g_assert_cmpstr(text, ==, expected);
}

static void press_char(SilktexSnippets *s, SilktexEditor *e, const char *ch)
{
    g_assert_false(silktex_snippets_handle_key(s, e, gdk_keyval_from_name(ch), 0));
    gtk_text_buffer_delete_selection(buffer_of(e), TRUE, TRUE);
    gtk_text_buffer_insert_at_cursor(buffer_of(e), ch, -1);
}

static void type_char(SilktexSnippets *s, SilktexEditor *e, const char *ch)
{
    press_char(s, e, ch);
    silktex_snippets_handle_key_release(s, e, gdk_keyval_from_name(ch), 0);
}

static void expand_snippet(SilktexSnippets *s, SilktexEditor *e, const char *prefix)
{
    silktex_editor_set_text(e, prefix, -1);
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(buffer_of(e), &end);
    gtk_text_buffer_place_cursor(buffer_of(e), &end);
    g_assert_true(silktex_snippets_handle_key(s, e, GDK_KEY_Tab, 0));
}

static void test_snippet_mirrors_and_last_placeholder(void)
{
    g_autoptr(SilktexSnippets) s = make_snippets();
    g_autoptr(SilktexEditor) e = silktex_editor_new();
    expand_snippet(s, e, "end");
    type_char(s, e, "a");
    type_char(s, e, "b");
    assert_text(e, "ab  [ab] ");
    g_assert_true(silktex_snippets_handle_key(s, e, GDK_KEY_Tab, 0));
    g_assert_true(silktex_snippets_handle_key(s, e, GDK_KEY_Tab, 0));
    type_char(s, e, "x");
    type_char(s, e, "y");
    type_char(s, e, "z");
    assert_text(e, "ab  [ab] xyz");
    /* Still active: Shift+Tab goes back instead of being passed on. */
    g_assert_true(silktex_snippets_handle_key(s, e, GDK_KEY_ISO_Left_Tab, GDK_SHIFT_MASK));
}

/* Tab pressed before the last letter was released must not lose that letter in the mirror. */
static void test_snippet_tab_before_release(void)
{
    g_autoptr(SilktexSnippets) s = make_snippets();
    g_autoptr(SilktexEditor) e = silktex_editor_new();
    expand_snippet(s, e, "env");
    press_char(s, e, "a");
    g_assert_true(silktex_snippets_handle_key(s, e, GDK_KEY_Tab, 0));
    silktex_snippets_handle_key_release(s, e, GDK_KEY_a, 0);
    assert_text(e, "<a></a>");
}

static void count_signal(GtkTextBuffer *buf, gpointer count)
{
    (void)buf;
    ++*(int *)count;
}

/* Releasing a key that changed nothing must not touch the text: it would fill the undo stack. */
static void test_snippet_unchanged_mirror_untouched(void)
{
    g_autoptr(SilktexSnippets) s = make_snippets();
    g_autoptr(SilktexEditor) e = silktex_editor_new();
    int changes = 0;
    expand_snippet(s, e, "env");
    type_char(s, e, "a");
    g_signal_connect(buffer_of(e), "changed", G_CALLBACK(count_signal), &changes);
    silktex_snippets_handle_key_release(s, e, GDK_KEY_Shift_L, 0);
    g_assert_cmpint(changes, ==, 0);
    g_signal_handlers_disconnect_by_data(buffer_of(e), &changes);
}

/* Once the cursor has left the snippet, Tab and Escape belong to the editor again. */
static void test_snippet_keys_outside_body(void)
{
    guint keys[] = {GDK_KEY_Tab, GDK_KEY_Escape};
    for (guint i = 0; i < G_N_ELEMENTS(keys); i++) {
        g_autoptr(SilktexSnippets) s = make_snippets();
        g_autoptr(SilktexEditor) e = silktex_editor_new();
        expand_snippet(s, e, "env");
        GtkTextIter end;
        gtk_text_buffer_get_end_iter(buffer_of(e), &end);
        gtk_text_buffer_insert(buffer_of(e), &end, "\n\nelsewhere ", -1);
        gtk_text_buffer_place_cursor(buffer_of(e), &end);
        g_assert_false(silktex_snippets_handle_key(s, e, keys[i], 0));
    }
}

/* One engine serves all tabs: a snippet left open in one must not reach into another. */
static void test_snippet_switch_and_close_tab(void)
{
    g_autoptr(SilktexSnippets) s = make_snippets();
    SilktexEditor *a = silktex_editor_new();
    g_autoptr(SilktexEditor) b = silktex_editor_new();
    silktex_editor_set_text(b, "other text", -1);

    expand_snippet(s, a, "env");
    type_char(s, b, "q");
    g_assert_false(silktex_snippets_handle_key(s, b, GDK_KEY_Escape, 0));
    assert_text(a, "<></>");

    expand_snippet(s, a, "env");
    g_object_unref(a);
    type_char(s, b, "q");
    g_assert_false(silktex_snippets_handle_key(s, b, GDK_KEY_Escape, 0));
}

/* ═══════════════════════════════════════════════════════════════════════
 *  editor.c
 * ═══════════════════════════════════════════════════════════════════════ */

/* Fresh directory inside the isolated cache dir, which GLib removes after each test. */
static char *make_dir(void)
{
    char *dir = g_build_filename(g_get_user_cache_dir(), "test-XXXXXX", NULL);
    g_mkdir_with_parents(g_get_user_cache_dir(), 0700);
    g_assert_nonnull(g_mkdtemp(dir));
    return dir;
}

/* New file "name" with this content in a fresh directory. */
static GFile *make_file(const char *name, const char *content, gssize len)
{
    g_autoptr(GError) error = NULL;
    g_autofree char *dir = make_dir();
    g_autofree char *path = g_build_filename(dir, name, NULL);
    g_file_set_contents(path, content, len, &error);
    g_assert_no_error(error);
    return g_file_new_for_path(path);
}

static void assert_selection(SilktexEditor *editor, int start, int end)
{
    GtkTextIter s, e;
    gtk_text_buffer_get_selection_bounds(GTK_TEXT_BUFFER(silktex_editor_get_buffer(editor)), &s,
                                         &e);
    g_assert_cmpint(gtk_text_iter_get_offset(&s), ==, start);
    g_assert_cmpint(gtk_text_iter_get_offset(&e), ==, end);
}

static void place_cursor(SilktexEditor *editor, int offset)
{
    GtkTextBuffer *buffer = GTK_TEXT_BUFFER(silktex_editor_get_buffer(editor));
    GtkTextIter it;
    gtk_text_buffer_get_iter_at_offset(buffer, &it, offset);
    gtk_text_buffer_place_cursor(buffer, &it);
}

static void test_editor_load_latin1(void)
{
    g_autoptr(SilktexEditor) editor = silktex_editor_new();
    g_autoptr(GFile) file = make_file("latin1.tex", "gr\xfc\xdf", -1);
    g_autoptr(GError) error = NULL;

    silktex_editor_set_text(editor, "keep me", -1);
    g_assert_false(silktex_editor_load_file(editor, file, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
    g_assert_null(silktex_editor_get_filename(editor));

    g_autofree char *text = silktex_editor_get_text(editor);
    g_assert_cmpstr(text, ==, "keep me");
}

static void test_editor_load_missing(void)
{
    g_autoptr(SilktexEditor) editor = silktex_editor_new();
    g_autoptr(GFile) file = g_file_new_for_path("/silktex_nonexistent_path_xyz.tex");
    g_autoptr(GError) error = NULL;

    g_assert_false(silktex_editor_load_file(editor, file, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
    g_assert_null(silktex_editor_get_filename(editor));
}

static void test_editor_save_external_change(void)
{
    g_autoptr(SilktexEditor) editor = silktex_editor_new();
    g_autoptr(GFile) file = make_file("doc.tex", "one", -1);
    g_autofree char *path = g_file_get_path(file);
    g_autofree char *on_disk = NULL;
    g_autoptr(GError) error = NULL;

    g_assert_true(silktex_editor_load_file(editor, file, &error));
    silktex_editor_set_text(editor, "mine", -1);
    g_assert_true(silktex_editor_save_file(editor, file, &error));
    silktex_editor_set_text(editor, "mine again", -1);
    g_assert_true(silktex_editor_save_file(editor, file, &error));

    g_usleep(20000);
    g_assert_true(g_file_set_contents(path, "theirs", -1, NULL));
    silktex_editor_set_text(editor, "mine, edited", -1);

    g_assert_false(silktex_editor_save_file(editor, file, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG);
    g_assert_true(silktex_editor_get_modified(editor));
    g_file_get_contents(path, &on_disk, NULL, NULL);
    g_assert_cmpstr(on_disk, ==, "theirs");
    g_clear_error(&error);

    silktex_editor_ignore_disk_changes(editor);
    g_assert_true(silktex_editor_save_file(editor, file, &error));
    g_assert_no_error(error);
    g_assert_false(silktex_editor_get_modified(editor));
    g_free(on_disk);
    g_file_get_contents(path, &on_disk, NULL, NULL);
    g_assert_cmpstr(on_disk, ==, "mine, edited");
}

static void test_editor_reload_keeps_cursor(void)
{
    g_autoptr(SilktexEditor) editor = silktex_editor_new();
    g_autoptr(GFile) file = make_file("doc.tex", "a\nb\nc\n", -1);
    g_autofree char *path = g_file_get_path(file);

    g_assert_true(silktex_editor_load_file(editor, file, NULL));
    g_autofree char *workfile = g_strdup(silktex_editor_get_workfile(editor));
    silktex_editor_goto_line(editor, 2);

    g_assert_true(g_file_set_contents(path, "a\nb\nchanged\n", -1, NULL));
    g_assert_true(silktex_editor_load_file(editor, file, NULL));
    g_assert_cmpint(silktex_editor_get_cursor_line(editor), ==, 2);
    g_assert_cmpstr(silktex_editor_get_workfile(editor), ==, workfile);
    g_assert_false(silktex_editor_get_modified(editor));
}

static void count_notify(GObject *object, GParamSpec *pspec, gpointer user_data)
{
    (*(int *)user_data)++;
}

/* The PDF, .aux and SyncTeX data of the last compile must survive saving. */
static void test_editor_save_keeps_build_files(void)
{
    g_autoptr(SilktexEditor) editor = silktex_editor_new();
    g_autoptr(GFile) first = make_file("first.tex", "x", -1);
    g_autoptr(GFile) second = make_file("second.tex", "x", -1);
    g_autofree char *workfile = g_strdup(silktex_editor_get_workfile(editor));
    const char *pdf = silktex_editor_get_pdffile(editor);
    int notified = 0;

    g_assert_true(g_file_set_contents(pdf, "%PDF", -1, NULL));
    silktex_editor_set_text(editor, "text", -1);
    g_signal_connect(editor, "notify::modified", G_CALLBACK(count_notify), &notified);

    g_assert_true(silktex_editor_save_file(editor, first, NULL));
    g_assert_cmpint(notified, ==, 1);
    g_assert_true(silktex_editor_save_file(editor, first, NULL));
    g_assert_true(silktex_editor_save_file(editor, second, NULL)); /* Save As */
    g_assert_cmpstr(silktex_editor_get_workfile(editor), ==, workfile);
    g_assert_true(g_file_test(silktex_editor_get_pdffile(editor), G_FILE_TEST_EXISTS));
}

static void test_editor_unref_removes_build_files(void)
{
    SilktexEditor *editor = silktex_editor_new();
    SilktexEditor *other = silktex_editor_new();
    silktex_editor_update_workfile(editor);
    silktex_editor_update_workfile(other);

    g_autofree char *workfile = g_strdup(silktex_editor_get_workfile(editor));
    g_autofree char *dir = g_path_get_dirname(workfile);
    g_autofree char *aux = g_strconcat(workfile, ".aux", NULL);
    g_autofree char *sub = g_build_filename(dir, "chapters", NULL);
    g_autofree char *sub_aux = g_build_filename(sub, "a.aux", NULL);
    g_autofree char *link = g_build_filename(dir, "link", NULL);
    g_autofree char *outside = make_dir();
    g_autofree char *outside_file = g_build_filename(outside, "keep", NULL);

    g_assert_true(g_file_test(workfile, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_set_contents(aux, "x", -1, NULL));
    g_assert_cmpint(g_mkdir(sub, 0700), ==, 0);
    g_assert_true(g_file_set_contents(sub_aux, "x", -1, NULL));
    g_assert_true(g_file_set_contents(outside_file, "x", -1, NULL));
    g_assert_cmpint(symlink(outside, link), ==, 0);

    g_object_unref(editor);

    g_assert_false(g_file_test(dir, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_test(outside_file, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_test(silktex_editor_get_workfile(other), G_FILE_TEST_EXISTS));
    g_object_unref(other);
}

static void test_editor_finalized(void)
{
    SilktexEditor *editor = silktex_editor_new();
    gpointer view = silktex_editor_get_view(editor);
    gpointer buffer = silktex_editor_get_buffer(editor);
    g_object_add_weak_pointer(view, &view);
    g_object_add_weak_pointer(buffer, &buffer);
    silktex_editor_apply_settings(editor);

    g_assert_finalize_object(editor);
    g_assert_null(view);
    g_assert_null(buffer);
}

static void test_editor_search(void)
{
    g_autoptr(SilktexEditor) editor = silktex_editor_new();
    silktex_editor_set_text(editor, "foo foofoo bar", -1);

    /* match right at the cursor, extended while typing */
    g_assert_true(silktex_editor_search(editor, "f", FALSE, FALSE, FALSE));
    assert_selection(editor, 0, 1);
    g_assert_true(silktex_editor_search(editor, "foo", FALSE, FALSE, FALSE));
    assert_selection(editor, 0, 3);

    /* next, directly adjacent match, wrap-around */
    g_assert_true(silktex_editor_search_next(editor, FALSE));
    assert_selection(editor, 4, 7);
    g_assert_true(silktex_editor_search_next(editor, FALSE));
    assert_selection(editor, 7, 10);
    g_assert_true(silktex_editor_search_next(editor, FALSE));
    assert_selection(editor, 0, 3);

    /* previous, with wrap-around */
    g_assert_true(silktex_editor_search_next(editor, TRUE));
    assert_selection(editor, 7, 10);
    g_assert_true(silktex_editor_search_next(editor, TRUE));
    assert_selection(editor, 4, 7);

    g_assert_false(silktex_editor_search(editor, "nope", FALSE, FALSE, FALSE));
    assert_selection(editor, 4, 7);
    g_assert_false(silktex_editor_search(editor, "", FALSE, FALSE, FALSE));
    g_assert_false(silktex_editor_search(editor, NULL, TRUE, FALSE, FALSE));
}

static void test_editor_search_backwards(void)
{
    g_autoptr(SilktexEditor) editor = silktex_editor_new();
    silktex_editor_set_text(editor, "abc abd abc", -1);
    place_cursor(editor, 7);

    g_assert_true(silktex_editor_search(editor, "ab", TRUE, FALSE, FALSE));
    assert_selection(editor, 4, 6);
    g_assert_true(silktex_editor_search_next(editor, FALSE));
    assert_selection(editor, 0, 2);
    g_assert_true(silktex_editor_search_next(editor, FALSE)); /* wraps */
    assert_selection(editor, 8, 10);
    g_assert_true(silktex_editor_search(editor, "abc", TRUE, FALSE, FALSE)); /* typing on */
    assert_selection(editor, 8, 11);
    g_assert_true(silktex_editor_search_next(editor, TRUE)); /* reversed: forward, wraps */
    assert_selection(editor, 0, 3);
}

static void test_editor_search_words_and_case(void)
{
    g_autoptr(SilktexEditor) editor = silktex_editor_new();
    silktex_editor_set_text(editor,
                            "xfoo foo \\subsection \\section{\xc3\x9c"
                            "ber} \xc3\xbc"
                            "ber",
                            -1);

    g_assert_true(silktex_editor_search(editor, "foo", FALSE, TRUE, TRUE));
    assert_selection(editor, 5, 8);
    g_assert_true(silktex_editor_search(editor, "\\section", FALSE, TRUE, TRUE));
    assert_selection(editor, 21, 29);
    g_assert_false(silktex_editor_search(editor, "sectio", FALSE, TRUE, TRUE));

    g_assert_true(silktex_editor_search(editor,
                                        "\xc3\xbc"
                                        "BER",
                                        FALSE, FALSE, FALSE));
    assert_selection(editor, 30, 34);
    g_assert_true(silktex_editor_search(editor,
                                        "\xc3\xbc"
                                        "ber",
                                        FALSE, FALSE, TRUE));
    assert_selection(editor, 36, 40);
}

static void test_editor_replace(void)
{
    g_autoptr(SilktexEditor) editor = silktex_editor_new();
    g_autofree char *text = NULL;

    /* each click replaces the next match; adjacent ones are not skipped */
    silktex_editor_set_text(editor, "aaa", -1);
    silktex_editor_replace(editor, "a", "aa", FALSE, FALSE, FALSE); /* selects only */
    assert_selection(editor, 0, 1);
    silktex_editor_replace(editor, "a", "bb", FALSE, FALSE, FALSE);
    assert_selection(editor, 2, 3);
    silktex_editor_replace(editor, "a", "bb", FALSE, FALSE, FALSE);
    silktex_editor_replace(editor, "a", "bb", FALSE, FALSE, FALSE);
    text = silktex_editor_get_text(editor);
    g_assert_cmpstr(text, ==, "bbbbbb");
    g_free(text);

    /* backwards, with a replacement that contains the term */
    silktex_editor_set_text(editor, "a a", -1);
    place_cursor(editor, 3);
    silktex_editor_replace(editor, "a", "aa", TRUE, FALSE, FALSE);
    assert_selection(editor, 2, 3);
    silktex_editor_replace(editor, "a", "aa", TRUE, FALSE, FALSE);
    assert_selection(editor, 0, 1);
    text = silktex_editor_get_text(editor);
    g_assert_cmpstr(text, ==, "a aa");
    g_free(text);

    /* case-insensitive beyond ASCII */
    silktex_editor_set_text(editor, "\xc3\x9c", -1);
    silktex_editor_replace(editor, "\xc3\xbc", "ue", FALSE, FALSE, FALSE);
    silktex_editor_replace(editor, "\xc3\xbc", "ue", FALSE, FALSE, FALSE);
    text = silktex_editor_get_text(editor);
    g_assert_cmpstr(text, ==, "ue");
}

static void test_editor_replace_all(void)
{
    g_autoptr(SilktexEditor) editor = silktex_editor_new();
    silktex_editor_set_text(editor, "foo xfoo foo", -1);

    silktex_editor_replace_all(editor, "", "!", FALSE, FALSE);
    g_autofree char *same = silktex_editor_get_text(editor);
    g_assert_cmpstr(same, ==, "foo xfoo foo");

    silktex_editor_replace_all(editor, "foo", "foofoo", TRUE, TRUE);
    g_autofree char *text = silktex_editor_get_text(editor);
    g_assert_cmpstr(text, ==, "foofoo xfoo foofoo");
}

static void test_editor_insert_package_once(void)
{
    g_autoptr(SilktexEditor) editor = silktex_editor_new();
    silktex_editor_set_text(editor,
                            "\\documentclass{article}\n"
                            "%\\usepackage{amsmath}\n"
                            "\\usepackage[demo]{xcolor, graphicx}\n"
                            "\\begin{document}\\end{document}\n",
                            -1);

    silktex_editor_insert_package(editor, "graphicx", NULL);
    silktex_editor_insert_package(editor, "amsmath", NULL);
    silktex_editor_insert_package(editor, "amsmath", NULL);

    g_autofree char *text = silktex_editor_get_text(editor);
    g_assert_cmpstr(text, ==,
                    "\\documentclass{article}\n"
                    "%\\usepackage{amsmath}\n"
                    "\\usepackage[demo]{xcolor, graphicx}\n"
                    "\\usepackage{amsmath}\n"
                    "\\begin{document}\\end{document}\n");
}

static void test_editor_textstyle(void)
{
    g_autoptr(SilktexEditor) editor = silktex_editor_new();
    silktex_editor_set_text(editor, "ab", -1);
    place_cursor(editor, 1);

    silktex_editor_apply_textstyle(editor, "bold");
    g_autofree char *text = silktex_editor_get_text(editor);
    g_assert_cmpstr(text, ==, "a\\textbf{}b");
    assert_selection(editor, 9, 9);
}

static void test_searchbar_marks_missing_term(void)
{
    GtkWidget *bar = g_object_ref_sink(GTK_WIDGET(silktex_searchbar_new()));
    g_autoptr(SilktexEditor) editor = silktex_editor_new();
    g_autoptr(SilktexEditor) other = silktex_editor_new();
    silktex_editor_set_text(editor, "foo", -1);
    silktex_editor_set_text(other, "bar", -1);
    silktex_searchbar_set_editor(SILKTEX_SEARCHBAR(bar), editor);

    GtkWidget *box = gtk_revealer_get_child(GTK_REVEALER(gtk_widget_get_first_child(bar)));
    GtkWidget *entry = gtk_widget_get_first_child(gtk_widget_get_first_child(box));
    g_assert_true(GTK_IS_SEARCH_ENTRY(entry));

    gtk_editable_set_text(GTK_EDITABLE(entry), "foo");
    g_assert_false(gtk_widget_has_css_class(entry, "error"));
    assert_selection(editor, 0, 3);
    gtk_editable_set_text(GTK_EDITABLE(entry), "foox");
    g_assert_true(gtk_widget_has_css_class(entry, "error"));
    gtk_editable_set_text(GTK_EDITABLE(entry), "");
    g_assert_false(gtk_widget_has_css_class(entry, "error"));

    /* Enter in another tab searches there for the term in the entry. */
    gtk_editable_set_text(GTK_EDITABLE(entry), "bar");
    g_assert_true(gtk_widget_has_css_class(entry, "error"));
    silktex_searchbar_set_editor(SILKTEX_SEARCHBAR(bar), other);
    g_assert_false(gtk_widget_has_css_class(entry, "error"));
    g_signal_emit_by_name(entry, "activate");
    assert_selection(other, 0, 3);

    g_object_run_dispose(G_OBJECT(bar));
    silktex_searchbar_set_editor(SILKTEX_SEARCHBAR(bar), NULL);
    g_object_unref(bar);
}

/* ═══════════════════════════════════════════════════════════════════════
 *  compiler.c, synctex.c
 * ═══════════════════════════════════════════════════════════════════════ */

#define TEX_LOOP "\\documentclass{article}\\begin{document}\\loop\\iftrue\\repeat\\end{document}\n"
#define TEX_OK   "\\documentclass{article}\\begin{document}Hi\\end{document}\n"

static gboolean skip_without(const char *program)
{
    g_autofree char *path = g_find_program_in_path(program);
    if (path == NULL) g_test_skip_printf("%s not installed", program);
    return path == NULL;
}

typedef struct {
    int finished;
    int errors;
} CompileCount;

static void on_compile_finished(SilktexCompiler *compiler, gpointer user_data)
{
    ((CompileCount *)user_data)->finished++;
}

static void on_compile_error(SilktexCompiler *compiler, gpointer user_data)
{
    ((CompileCount *)user_data)->errors++;
}

static SilktexCompiler *start_compiler(CompileCount *count)
{
    SilktexCompiler *compiler = silktex_compiler_new();
    g_signal_connect(compiler, "compile-finished", G_CALLBACK(on_compile_finished), count);
    g_signal_connect(compiler, "compile-error", G_CALLBACK(on_compile_error), count);
    silktex_compiler_start(compiler);
    return compiler;
}

static void run_main_loop_ms(int ms)
{
    gint64 end = g_get_monotonic_time() + ms * 1000;
    while (g_get_monotonic_time() < end) {
        if (!g_main_context_iteration(NULL, FALSE)) g_usleep(5000);
    }
}

static void wait_for_result(CompileCount *count)
{
    for (int i = 0; i < 6000 && count->finished + count->errors == 0; i++)
        run_main_loop_ms(10);
}

static void wait_until_compiling(SilktexCompiler *compiler)
{
    for (int i = 0; i < 500 && !silktex_compiler_is_compiling(compiler); i++)
        run_main_loop_ms(10);
    g_assert_true(silktex_compiler_is_compiling(compiler));
}

static void assert_stops_quickly(SilktexCompiler *compiler)
{
    gint64 start = g_get_monotonic_time();
    silktex_compiler_stop(compiler);
    g_assert_cmpint(g_get_monotonic_time() - start, <, 3 * G_USEC_PER_SEC);
    g_assert_false(silktex_compiler_is_compiling(compiler));
}

static void test_compiler_stop_endless_document(void)
{
    if (skip_without("pdflatex")) return;
    CompileCount count = {0};
    SilktexCompiler *compiler = start_compiler(&count);
    g_autoptr(SilktexEditor) editor = silktex_editor_new();
    silktex_editor_set_text(editor, TEX_LOOP, -1);
    silktex_editor_update_workfile(editor);

    silktex_compiler_request_compile(compiler, editor);
    run_main_loop_ms(1500);
    g_assert_true(silktex_compiler_is_compiling(compiler));
    assert_stops_quickly(compiler);

    /* a result that arrives late must not reach a window that is going away */
    run_main_loop_ms(100);
    g_assert_cmpint(count.finished + count.errors, ==, 0);
    g_assert_finalize_object(compiler);
}

static void test_compiler_stop_right_after_request(void)
{
    if (skip_without("pdflatex")) return;
    g_autoptr(SilktexEditor) editor = silktex_editor_new();
    silktex_editor_set_text(editor, TEX_LOOP, -1);
    silktex_editor_update_workfile(editor);

    /* hit the window between the request and the typesetter being up */
    for (int i = 0; i < 20; i++) {
        CompileCount count = {0};
        SilktexCompiler *compiler = start_compiler(&count);
        silktex_compiler_request_compile(compiler, editor);
        g_usleep(i * 500);
        assert_stops_quickly(compiler);
        run_main_loop_ms(20);
        g_assert_finalize_object(compiler);
    }
}

/* latexmk and shell wrappers leave a grandchild that keeps the output pipe open. */
static void test_compiler_stop_wrapper_script(void)
{
    CompileCount count = {0};
    g_autoptr(GFile) script = make_file("wrapper", "#!/bin/sh\nsleep 30\necho done\n", -1);
    g_autofree char *path = g_file_get_path(script);
    g_assert_cmpint(g_chmod(path, 0700), ==, 0);

    SilktexCompiler *compiler = start_compiler(&count);
    g_autoptr(SilktexEditor) editor = silktex_editor_new();
    silktex_editor_update_workfile(editor);
    silktex_compiler_set_typesetter(compiler, path);
    silktex_compiler_request_compile(compiler, editor);
    wait_until_compiling(compiler);
    run_main_loop_ms(300);
    assert_stops_quickly(compiler);
    run_main_loop_ms(20);
    g_assert_finalize_object(compiler);
}

static void test_compiler_force_replaces_endless_run(void)
{
    if (skip_without("pdflatex")) return;
    CompileCount count = {0};
    SilktexCompiler *compiler = start_compiler(&count);
    g_autoptr(SilktexEditor) editor = silktex_editor_new();
    silktex_editor_set_text(editor, TEX_LOOP, -1);
    silktex_editor_update_workfile(editor);
    silktex_compiler_request_compile(compiler, editor);
    run_main_loop_ms(1000);

    silktex_editor_set_text(editor, TEX_OK, -1);
    silktex_editor_update_workfile(editor);
    silktex_compiler_force_compile(compiler, editor);
    wait_for_result(&count);
    g_assert_cmpint(count.finished, ==, 1);
    g_assert_cmpint(count.errors, ==, 0);
    g_assert_true(g_file_test(silktex_editor_get_pdffile(editor), G_FILE_TEST_EXISTS));

    silktex_compiler_stop(compiler);
    g_object_unref(compiler);
}

static void test_compiler_missing_typesetter(void)
{
    CompileCount count = {0};
    SilktexCompiler *compiler = start_compiler(&count);
    g_autoptr(SilktexEditor) editor = silktex_editor_new();
    silktex_editor_update_workfile(editor);

    silktex_compiler_set_typesetter(compiler, "silktex-no-such-tex");
    g_test_expect_message(NULL, G_LOG_LEVEL_WARNING, "*Failed to run typesetter*");
    silktex_compiler_request_compile(compiler, editor);
    wait_for_result(&count);
    g_test_assert_expected_messages();
    g_assert_cmpint(count.errors, ==, 1);
    g_assert_nonnull(strstr(silktex_compiler_get_log(compiler), "silktex-no-such-tex"));

    silktex_compiler_stop(compiler);
    g_object_unref(compiler);
}

static void test_compiler_closed_document_is_silent(void)
{
    if (skip_without("pdflatex")) return;
    CompileCount count = {0};
    SilktexCompiler *compiler = start_compiler(&count);
    SilktexEditor *editor = silktex_editor_new();
    silktex_editor_set_text(editor, TEX_OK, -1);
    silktex_editor_update_workfile(editor);
    silktex_compiler_request_compile(compiler, editor);
    wait_until_compiling(compiler);
    g_assert_finalize_object(editor); /* the worker holds no reference */

    run_main_loop_ms(3000);
    g_assert_false(silktex_compiler_is_compiling(compiler));
    g_assert_cmpint(count.finished + count.errors, ==, 0);
    silktex_compiler_stop(compiler);
    g_object_unref(compiler);
}

/* A document with a chapter in a subdirectory, a bibliography and an index. */
static void check_multi_file_document(const char *typesetter)
{
    if (skip_without(typesetter) || skip_without("bibtex") || skip_without("makeindex")) return;
    const char *tex = "\\documentclass{article}\\usepackage{makeidx}\\makeindex\\begin{document}\n"
                      "A\\index{a} \\cite{key}\n\\include{chapters/one}\n"
                      "\\bibliographystyle{plain}\\bibliography{refs}\\printindex\\end{document}\n";
    g_autoptr(GFile) file = make_file("main.tex", tex, -1);
    g_autoptr(GFile) dir = g_file_get_parent(file);
    g_autofree char *dir_path = g_file_get_path(dir);
    g_autofree char *bib = g_build_filename(dir_path, "refs.bib", NULL);
    g_autofree char *chapters = g_build_filename(dir_path, "chapters", NULL);
    g_autofree char *chapter = g_build_filename(chapters, "one.tex", NULL);
    g_assert_true(g_file_set_contents(bib, "@misc{key, title={T}, author={A}}\n", -1, NULL));
    g_assert_cmpint(g_mkdir(chapters, 0700), ==, 0);
    g_assert_true(g_file_set_contents(chapter, "One\n", -1, NULL));

    CompileCount count = {0};
    SilktexCompiler *compiler = start_compiler(&count);
    g_autoptr(SilktexEditor) editor = silktex_editor_new();
    g_assert_true(silktex_editor_load_file(editor, file, NULL));
    silktex_editor_update_workfile(editor);
    silktex_compiler_set_typesetter(compiler, typesetter);
    silktex_compiler_request_compile(compiler, editor);
    wait_for_result(&count);
    if (count.finished != 1) g_test_message("%s", silktex_compiler_get_log(compiler));
    g_assert_cmpint(count.finished, ==, 1);
    g_assert_true(g_file_test(silktex_editor_get_pdffile(editor), G_FILE_TEST_EXISTS));

    g_assert_true(silktex_compiler_run_bibtex(compiler, editor));
    g_assert_nonnull(strstr(silktex_compiler_get_log(compiler), "refs.bib"));
    g_assert_true(silktex_compiler_run_makeindex(compiler, editor));

    silktex_compiler_stop(compiler);
    g_object_unref(compiler);
}

static void test_compiler_multi_file_pdflatex(void)
{
    check_multi_file_document("pdflatex");
}

static void test_compiler_multi_file_latexmk(void)
{
    check_multi_file_document("latexmk");
}

/* A click on \input text must not move the cursor in the main file. */
static void test_synctex_inverse_other_file(void)
{
    g_autoptr(SilktexEditor) editor = silktex_editor_new();
    silktex_editor_set_text(editor, "1\n2\n3\n4\n", -1);

    g_autoptr(GFile) tool =
        make_file("synctex",
                  "#!/bin/sh\nprintf 'SyncTeX result begin\\nOutput:x.pdf\\nInput:%s\\nLine:3\\n' "
                  "\"$FAKE_INPUT\"\n",
                  -1);
    g_autoptr(GFile) dir = g_file_get_parent(tool);
    g_autofree char *tool_path = g_file_get_path(tool);
    g_autofree char *dir_path = g_file_get_path(dir);
    g_autofree char *old_path = g_strdup(g_getenv("PATH"));
    g_autofree char *new_path = g_strdup_printf("%s:%s", dir_path, old_path);
    g_assert_cmpint(g_chmod(tool_path, 0700), ==, 0);
    g_setenv("PATH", new_path, TRUE);

    g_setenv("FAKE_INPUT", "/somewhere/chapters/one.tex", TRUE);
    g_assert_false(silktex_synctex_inverse(editor, "x.pdf", 0, 1, 1));
    g_assert_cmpint(silktex_editor_get_cursor_line(editor), ==, 0);

    g_setenv("FAKE_INPUT", silktex_editor_get_workfile(editor), TRUE);
    g_assert_true(silktex_synctex_inverse(editor, "x.pdf", 0, 1, 1));
    g_assert_cmpint(silktex_editor_get_cursor_line(editor), ==, 2);

    g_unsetenv("FAKE_INPUT");
    g_setenv("PATH", old_path, TRUE);
}

/* ── editor-view.c ───────────────────────────────────────────────────────── */

/* Bounding box of all pixels with exactly this colour; FALSE if there are none. */
static gboolean find_color(GtkWidget *view, guint8 r, guint8 g, guint8 b, GdkRectangle *box)
{
    /* The view paints on the frame clock; ask for a frame and wait for it. */
    gtk_widget_queue_draw(view);
    for (int i = 0; i < 30; i++) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(5000);
    }
    int w = gtk_widget_get_width(view), h = gtk_widget_get_height(view);
    g_autoptr(GdkPaintable) paintable = gtk_widget_paintable_new(view);
    GtkSnapshot *snapshot = gtk_snapshot_new();
    gdk_paintable_snapshot(paintable, snapshot, w, h);
    GskRenderNode *node = gtk_snapshot_free_to_node(snapshot);
    g_assert_nonnull(node);

    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
    cairo_t *cr = cairo_create(surface);
    gsk_render_node_draw(node, cr);
    cairo_destroy(cr);
    gsk_render_node_unref(node);
    cairo_surface_flush(surface);

    int x0 = w, y0 = h, x1 = -1, y1 = -1;
    guint32 want = (guint32)r << 16 | (guint32)g << 8 | b;
    const guint8 *data = cairo_image_surface_get_data(surface);
    int stride = cairo_image_surface_get_stride(surface);
    for (int y = 0; y < h; y++) {
        const guint32 *row = (const guint32 *)(data + y * stride);
        for (int x = 0; x < w; x++) {
            if ((row[x] & 0xffffff) != want) continue;
            x0 = MIN(x0, x);
            x1 = MAX(x1, x);
            y0 = MIN(y0, y);
            y1 = MAX(y1, y);
        }
    }
    cairo_surface_destroy(surface);
    *box = (GdkRectangle){x0, y0, x1 - x0 + 1, y1 - y0 + 1};
    return x1 >= 0;
}

static GdkRectangle caret_at(SilktexEditor *e, int offset)
{
    GtkTextView *view = GTK_TEXT_VIEW(silktex_editor_get_view(e));
    GtkTextIter iter;
    GdkRectangle r;
    gtk_text_buffer_get_iter_at_offset(buffer_of(e), &iter, offset);
    gtk_text_view_get_iter_location(view, &iter, &r);
    gtk_text_view_buffer_to_window_coords(view, GTK_TEXT_WINDOW_WIDGET, r.x, r.y, &r.x, &r.y);
    return r;
}

/* A collaborator's cursor stays at its place in the text and carries the name. */
static void test_editor_view_peer_cursor(void)
{
    /* With a window on screen GDK sometimes warns about skipped frames on macOS. */
    GLogLevelFlags fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
    g_autoptr(SilktexEditor) e = silktex_editor_new();
    silktex_editor_set_text(e, "first line\nsecond line\nthird line", -1);
    GtkWidget *view = silktex_editor_get_view(e);
    SilktexEditorView *ev = SILKTEX_EDITOR_VIEW(view);
    GtkWidget *window = gtk_window_new();
    gtk_window_set_default_size(GTK_WINDOW(window), 500, 300);
    gtk_window_set_child(GTK_WINDOW(window), view);
    gtk_window_present(GTK_WINDOW(window));

    GdkRectangle box, caret;
    silktex_editor_view_set_peer(ev, "p", NULL, "#1234ab", -1);
    g_assert_false(find_color(view, 0x12, 0x34, 0xab, &box)); /* position still unknown */

    silktex_editor_view_set_peer(ev, "p", NULL, "#1234ab", 26); /* in the third line */
    g_assert_true(find_color(view, 0x12, 0x34, 0xab, &box));
    caret = caret_at(e, 26);
    g_assert_cmpint(box.width, ==, 2);
    g_assert_cmpint(ABS(box.x + 1 - caret.x), <=, 1);
    g_assert_cmpint(ABS(box.y - caret.y), <=, 1);

    /* Text before the cursor and at the cursor moves it along. */
    GtkTextIter iter;
    gtk_text_buffer_get_iter_at_offset(buffer_of(e), &iter, 23);
    gtk_text_buffer_insert(buffer_of(e), &iter, "abc", -1);
    gtk_text_buffer_get_iter_at_offset(buffer_of(e), &iter, 29);
    gtk_text_buffer_insert(buffer_of(e), &iter, "d", -1);
    g_assert_true(find_color(view, 0x12, 0x34, 0xab, &box));
    g_assert_cmpint(ABS(box.x + 1 - caret_at(e, 30).x), <=, 1);

    /* The name is above the cursor, but below it in the first line. */
    silktex_editor_view_set_peer(ev, "p", "Emmy", "#1234ab", -1);
    g_assert_true(find_color(view, 0x12, 0x34, 0xab, &box));
    g_assert_cmpint(box.width, >, 10);
    g_assert_cmpint(box.y, <, caret_at(e, 30).y - 5);
    silktex_editor_view_set_peer(ev, "p", "Emmy", "#1234ab", 2);
    g_assert_true(find_color(view, 0x12, 0x34, 0xab, &box));
    g_assert_cmpint(ABS(box.y - caret_at(e, 2).y), <=, 1);
    g_assert_cmpint(box.y + box.height, >, caret_at(e, 11).y + 5);

    silktex_editor_view_remove_peer(ev, "p");
    g_assert_false(find_color(view, 0x12, 0x34, 0xab, &box));

    /* Closing the document while somebody is still in it. */
    silktex_editor_view_set_peer(ev, "p", "Emmy", "#1234ab", 3);
    gtk_window_destroy(GTK_WINDOW(window));
    g_log_set_always_fatal(fatal);
}

/* What others wrote is coloured until it is accepted; our own text never is. */
static void test_editor_view_highlight(void)
{
    /* With a window on screen GDK sometimes warns about skipped frames on macOS. */
    GLogLevelFlags fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);

    GtkSourceBuffer *source = gtk_source_buffer_new(NULL);
    GtkTextBuffer *buffer = GTK_TEXT_BUFFER(source);
    SilktexEditorView *ev = SILKTEX_EDITOR_VIEW(silktex_editor_view_new(source));
    g_object_ref_sink(ev);
    gtk_text_buffer_set_text(buffer, "äb theirs cd", -1);
    g_assert_false(silktex_editor_view_has_highlights(ev));

    silktex_editor_view_highlight(ev, 3, 6, "#d79921");
    g_assert_true(silktex_editor_view_has_highlights(ev));

    /* "the|irs": typing in the middle leaves a gap in the highlight. */
    GtkTextIter iter;
    gtk_text_buffer_get_iter_at_offset(buffer, &iter, 6);
    gtk_text_buffer_insert(buffer, &iter, "üü", -1);
    static const gboolean expected[] = {0, 0, 0, 1, 1, 1, 0, 0, 1, 1, 1, 0, 0, 0};
    for (guint i = 0; i < G_N_ELEMENTS(expected); i++) {
        gtk_text_buffer_get_iter_at_offset(buffer, &iter, (int)i);
        g_autoptr(GSList) tags = gtk_text_iter_get_tags(&iter);
        g_assert_cmpint(g_slist_length(tags), ==, expected[i]);
    }

    /* A second person writes over it: one colour at a time. */
    silktex_editor_view_highlight(ev, 3, 2, "#458588");
    gtk_text_buffer_get_iter_at_offset(buffer, &iter, 3);
    g_autoptr(GSList) tags = gtk_text_iter_get_tags(&iter);
    g_assert_cmpint(g_slist_length(tags), ==, 1);

    silktex_editor_view_clear_highlights(ev);
    g_assert_false(silktex_editor_view_has_highlights(ev));

    g_object_unref(ev);
    g_object_unref(source);
    g_log_set_always_fatal(fatal);
}

/* ── preview.c ───────────────────────────────────────────────────────────── */

/* The next compile run writes into the file while the preview still shows it. */
static void test_preview_file_overwritten(void)
{
    /* With a window on screen GDK sometimes warns about skipped frames on macOS. */
    GLogLevelFlags fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);

    g_autofree char *path = g_build_filename(g_get_user_cache_dir(), "preview.pdf", NULL);
    g_mkdir_with_parents(g_get_user_cache_dir(), 0700);
    cairo_surface_t *surface = cairo_pdf_surface_create(path, 200, 200);
    cairo_t *cr = cairo_create(surface);
    cairo_set_source_rgb(cr, 0, 1, 0);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_destroy(surface);

    SilktexPreview *preview = silktex_preview_new();
    g_assert_true(silktex_preview_load_file(preview, path));
    g_assert_true(g_file_set_contents_full(path, "", 0, G_FILE_SET_CONTENTS_NONE, 0600, NULL));

    GtkWidget *window = gtk_window_new();
    gtk_window_set_default_size(GTK_WINDOW(window), 400, 400);
    gtk_window_set_child(GTK_WINDOW(window), GTK_WIDGET(preview));
    gtk_window_present(GTK_WINDOW(window));
    GdkRectangle box;
    g_assert_true(find_color(GTK_WIDGET(preview), 0, 255, 0, &box));

    gtk_window_destroy(GTK_WINDOW(window));
    g_log_set_always_fatal(fatal);
}

int main(int argc, char *argv[])
{
    /* Never touch the developer's real config: every XDG dir points to a temp dir. */
    g_test_init(&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);
    if (!gtk_init_check()) return 77;
    adw_init();
    config_init();

    /* editor.c, searchbar.c, compiler.c, synctex.c */
    g_test_add_func("/editor/load/latin1", test_editor_load_latin1);
    g_test_add_func("/editor/load/missing", test_editor_load_missing);
    g_test_add_func("/editor/save/external_change", test_editor_save_external_change);
    g_test_add_func("/editor/load/reload_keeps_cursor", test_editor_reload_keeps_cursor);
    g_test_add_func("/editor/save/keeps_build_files", test_editor_save_keeps_build_files);
    g_test_add_func("/editor/unref/removes_build_files", test_editor_unref_removes_build_files);
    g_test_add_func("/editor/unref/finalized", test_editor_finalized);
    g_test_add_func("/editor/search/forward", test_editor_search);
    g_test_add_func("/editor/search/backwards", test_editor_search_backwards);
    g_test_add_func("/editor/search/words_and_case", test_editor_search_words_and_case);
    g_test_add_func("/editor/replace/one", test_editor_replace);
    g_test_add_func("/editor/replace/all", test_editor_replace_all);
    g_test_add_func("/editor/insert_package_once", test_editor_insert_package_once);
    g_test_add_func("/editor/textstyle_without_selection", test_editor_textstyle);
    g_test_add_func("/searchbar/marks_missing_term", test_searchbar_marks_missing_term);
    g_test_add_func("/compiler/stop/endless_document", test_compiler_stop_endless_document);
    g_test_add_func("/compiler/stop/right_after_request", test_compiler_stop_right_after_request);
    g_test_add_func("/editor_view/peer_cursor", test_editor_view_peer_cursor);
    g_test_add_func("/editor_view/highlight", test_editor_view_highlight);
    g_test_add_func("/preview/file_overwritten", test_preview_file_overwritten);
    g_test_add_func("/compiler/stop/wrapper_script", test_compiler_stop_wrapper_script);
    g_test_add_func("/compiler/force_replaces_endless_run",
                    test_compiler_force_replaces_endless_run);
    g_test_add_func("/compiler/missing_typesetter", test_compiler_missing_typesetter);
    g_test_add_func("/compiler/closed_document_is_silent", test_compiler_closed_document_is_silent);
    g_test_add_func("/compiler/multi_file/pdflatex", test_compiler_multi_file_pdflatex);
    g_test_add_func("/compiler/multi_file/latexmk", test_compiler_multi_file_latexmk);
    g_test_add_func("/synctex/inverse_other_file", test_synctex_inverse_other_file);

    /* snippets.c */
    g_test_add_func("/snippets/mirrors_and_last_placeholder",
                    test_snippet_mirrors_and_last_placeholder);
    g_test_add_func("/snippets/tab_before_release", test_snippet_tab_before_release);
    g_test_add_func("/snippets/unchanged_mirror_untouched",
                    test_snippet_unchanged_mirror_untouched);
    g_test_add_func("/snippets/keys_outside_body", test_snippet_keys_outside_body);
    g_test_add_func("/snippets/switch_and_close_tab", test_snippet_switch_and_close_tab);

    return g_test_run();
}
