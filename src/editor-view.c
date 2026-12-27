/*
 * SilkTex - Modern LaTeX Editor
 * Copyright (C) 2026 Bela Georg Barthelmes
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "editor-view.h"

#define CARET_WIDTH      2
#define LABEL_PADDING    4
#define LABEL_RADIUS     4
#define LABEL_MAX_WIDTH  160
#define LABEL_FONT_SCALE 0.8
#define HIGHLIGHT_ALPHA  0.35

typedef struct {
    GtkTextMark *mark; /* NULL until the position is known */
    char *name;
    GdkRGBA color;
} Peer;

struct _SilktexEditorView {
    GtkSourceView parent_instance;
    GHashTable *peers;      /* peer id → Peer* */
    GHashTable *highlights; /* colour → GtkTextTag* */
};

G_DEFINE_FINAL_TYPE(SilktexEditorView, silktex_editor_view, GTK_SOURCE_TYPE_VIEW)

static void peer_free(gpointer data)
{
    Peer *peer = data;
    if (peer->mark) {
        if (!gtk_text_mark_get_deleted(peer->mark))
            gtk_text_buffer_delete_mark(gtk_text_mark_get_buffer(peer->mark), peer->mark);
        g_object_unref(peer->mark);
    }
    g_free(peer->name);
    g_free(peer);
}

static void append_rounded(GtkSnapshot *snapshot, const GdkRGBA *color, float x, float y, float w,
                           float h, float radius)
{
    GskRoundedRect rect;
    gsk_rounded_rect_init_from_rect(&rect, &GRAPHENE_RECT_INIT(x, y, w, h), radius);
    gtk_snapshot_push_rounded_clip(snapshot, &rect);
    gtk_snapshot_append_color(snapshot, color, &rect.bounds);
    gtk_snapshot_pop(snapshot);
}

/* Black or white, whichever is easier to read on the colour. */
static GdkRGBA text_color_on(const GdkRGBA *bg)
{
    double luma = 0.299 * bg->red + 0.587 * bg->green + 0.114 * bg->blue;
    return luma > 0.5 ? (GdkRGBA){0, 0, 0, 1} : (GdkRGBA){1, 1, 1, 1};
}

static PangoLayout *create_name_layout(GtkWidget *widget, const char *name)
{
    /* The interface font, not the monospace one of the view. */
    g_autofree char *font_name = NULL;
    g_object_get(gtk_widget_get_settings(widget), "gtk-font-name", &font_name, NULL);
    PangoFontDescription *font = pango_font_description_from_string(font_name ? font_name : "Sans");
    int size = pango_font_description_get_size(font);
    if (size > 0 && !pango_font_description_get_size_is_absolute(font))
        pango_font_description_set_size(font, (int)(size * LABEL_FONT_SCALE));
    pango_font_description_set_weight(font, PANGO_WEIGHT_SEMIBOLD);

    PangoLayout *layout = gtk_widget_create_pango_layout(widget, name);
    pango_layout_set_font_description(layout, font);
    pango_layout_set_single_paragraph_mode(layout, TRUE);
    pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
    int width = 0;
    pango_layout_get_pixel_size(layout, &width, NULL);
    if (width > LABEL_MAX_WIDTH) pango_layout_set_width(layout, LABEL_MAX_WIDTH * PANGO_SCALE);
    pango_font_description_free(font);
    return layout;
}

static void draw_peer(SilktexEditorView *self, GtkSnapshot *snapshot, const Peer *peer)
{
    GtkTextView *view = GTK_TEXT_VIEW(self);
    GtkTextIter iter;
    GdkRectangle caret, visible;
    gtk_text_buffer_get_iter_at_mark(gtk_text_view_get_buffer(view), &iter, peer->mark);
    gtk_text_view_get_iter_location(view, &iter, &caret);
    gtk_text_view_get_visible_rect(view, &visible);

    gtk_snapshot_append_color(
        snapshot, &peer->color,
        &GRAPHENE_RECT_INIT(caret.x - CARET_WIDTH / 2.0f, caret.y, CARET_WIDTH, caret.height));
    if (!peer->name || !*peer->name) return;

    g_autoptr(PangoLayout) layout = create_name_layout(GTK_WIDGET(self), peer->name);
    int w, h;
    pango_layout_get_pixel_size(layout, &w, &h);
    w += 2 * LABEL_PADDING;

    int x = MIN(caret.x - CARET_WIDTH / 2, visible.x + visible.width - w);
    int y = caret.y - h;
    if (y < visible.y) y = caret.y + caret.height; /* no room above the first line */

    GdkRGBA text = text_color_on(&peer->color);
    append_rounded(snapshot, &peer->color, x, y, w, h, LABEL_RADIUS);
    gtk_snapshot_save(snapshot);
    gtk_snapshot_translate(snapshot, &GRAPHENE_POINT_INIT(x + LABEL_PADDING, y));
    gtk_snapshot_append_layout(snapshot, layout, &text);
    gtk_snapshot_restore(snapshot);
}

/* Positions are looked up while drawing, so they fit after every edit, zoom or line wrap. */
static void silktex_editor_view_snapshot_layer(GtkTextView *view, GtkTextViewLayer layer,
                                               GtkSnapshot *snapshot)
{
    SilktexEditorView *self = SILKTEX_EDITOR_VIEW(view);
    GTK_TEXT_VIEW_CLASS(silktex_editor_view_parent_class)->snapshot_layer(view, layer, snapshot);
    if (layer != GTK_TEXT_VIEW_LAYER_ABOVE_TEXT) return;

    GHashTableIter it;
    gpointer value;
    g_hash_table_iter_init(&it, self->peers);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
        const Peer *peer = value;
        if (peer->mark && !gtk_text_mark_get_deleted(peer->mark)) draw_peer(self, snapshot, peer);
    }
}

static void silktex_editor_view_dispose(GObject *object)
{
    g_hash_table_remove_all(SILKTEX_EDITOR_VIEW(object)->peers);
    G_OBJECT_CLASS(silktex_editor_view_parent_class)->dispose(object);
}

static void silktex_editor_view_finalize(GObject *object)
{
    g_hash_table_unref(SILKTEX_EDITOR_VIEW(object)->peers);
    g_hash_table_unref(SILKTEX_EDITOR_VIEW(object)->highlights);
    G_OBJECT_CLASS(silktex_editor_view_parent_class)->finalize(object);
}

static void silktex_editor_view_class_init(SilktexEditorViewClass *klass)
{
    G_OBJECT_CLASS(klass)->dispose = silktex_editor_view_dispose;
    G_OBJECT_CLASS(klass)->finalize = silktex_editor_view_finalize;
    GTK_TEXT_VIEW_CLASS(klass)->snapshot_layer = silktex_editor_view_snapshot_layer;
}

static void silktex_editor_view_init(SilktexEditorView *self)
{
    self->peers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, peer_free);
    self->highlights = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
}

static void remove_highlights(SilktexEditorView *self, const GtkTextIter *start,
                              const GtkTextIter *end)
{
    GHashTableIter it;
    gpointer tag;
    g_hash_table_iter_init(&it, self->highlights);
    while (g_hash_table_iter_next(&it, NULL, &tag))
        gtk_text_buffer_remove_tag(gtk_text_view_get_buffer(GTK_TEXT_VIEW(self)), tag, start, end);
}

/* Text typed into a highlighted passage would take on its colour. */
static void on_text_inserted(GtkTextBuffer *buffer, const GtkTextIter *end, const char *text,
                             int len, SilktexEditorView *self)
{
    GtkTextIter start = *end;
    gtk_text_iter_backward_chars(&start, (int)g_utf8_strlen(text, len));
    remove_highlights(self, &start, end);
}

GtkWidget *silktex_editor_view_new(GtkSourceBuffer *buffer)
{
    GtkWidget *self = g_object_new(SILKTEX_TYPE_EDITOR_VIEW, "buffer", buffer, NULL);
    g_signal_connect_object(buffer, "insert-text", G_CALLBACK(on_text_inserted), self,
                            G_CONNECT_AFTER);
    return self;
}

void silktex_editor_view_set_peer(SilktexEditorView *self, const char *peer_id, const char *name,
                                  const char *color, int offset)
{
    g_return_if_fail(SILKTEX_IS_EDITOR_VIEW(self));
    g_return_if_fail(peer_id != NULL && color != NULL);

    Peer *peer = g_hash_table_lookup(self->peers, peer_id);
    if (!peer) {
        peer = g_new0(Peer, 1);
        g_hash_table_insert(self->peers, g_strdup(peer_id), peer);
    }
    g_free(peer->name);
    peer->name = g_strdup(name);
    if (!gdk_rgba_parse(&peer->color, color)) peer->color = (GdkRGBA){0.5, 0.5, 0.5, 1};

    if (offset >= 0) {
        GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(self));
        GtkTextIter iter;
        gtk_text_buffer_get_iter_at_offset(buffer, &iter, offset);
        /* Right gravity: text inserted at the cursor moves it along, like the person's own. */
        if (peer->mark)
            gtk_text_buffer_move_mark(buffer, peer->mark, &iter);
        else
            peer->mark = g_object_ref(gtk_text_buffer_create_mark(buffer, NULL, &iter, FALSE));
    }
    gtk_widget_queue_draw(GTK_WIDGET(self));
}

void silktex_editor_view_remove_peer(SilktexEditorView *self, const char *peer_id)
{
    g_return_if_fail(SILKTEX_IS_EDITOR_VIEW(self));
    if (g_hash_table_remove(self->peers, peer_id)) gtk_widget_queue_draw(GTK_WIDGET(self));
}

void silktex_editor_view_remove_all_peers(SilktexEditorView *self)
{
    g_return_if_fail(SILKTEX_IS_EDITOR_VIEW(self));
    g_hash_table_remove_all(self->peers);
    gtk_widget_queue_draw(GTK_WIDGET(self));
}

void silktex_editor_view_highlight(SilktexEditorView *self, int offset, int length,
                                   const char *color)
{
    g_return_if_fail(SILKTEX_IS_EDITOR_VIEW(self));
    g_return_if_fail(color != NULL);

    GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(self));
    GtkTextTag *tag = g_hash_table_lookup(self->highlights, color);
    if (!tag) {
        GdkRGBA rgba;
        if (!gdk_rgba_parse(&rgba, color)) return;
        rgba.alpha = HIGHLIGHT_ALPHA;
        tag = gtk_text_buffer_create_tag(buffer, NULL, "background-rgba", &rgba, NULL);
        g_hash_table_insert(self->highlights, g_strdup(color), g_object_ref(tag));
    }

    GtkTextIter start, end;
    gtk_text_buffer_get_iter_at_offset(buffer, &start, offset);
    gtk_text_buffer_get_iter_at_offset(buffer, &end, offset + length);
    remove_highlights(self, &start, &end);
    gtk_text_buffer_apply_tag(buffer, tag, &start, &end);
}

gboolean silktex_editor_view_has_highlights(SilktexEditorView *self)
{
    g_return_val_if_fail(SILKTEX_IS_EDITOR_VIEW(self), FALSE);

    GHashTableIter it;
    gpointer tag;
    g_hash_table_iter_init(&it, self->highlights);
    while (g_hash_table_iter_next(&it, NULL, &tag)) {
        GtkTextIter iter;
        gtk_text_buffer_get_start_iter(gtk_text_view_get_buffer(GTK_TEXT_VIEW(self)), &iter);
        if (gtk_text_iter_has_tag(&iter, tag) || gtk_text_iter_forward_to_tag_toggle(&iter, tag))
            return TRUE;
    }
    return FALSE;
}

void silktex_editor_view_clear_highlights(SilktexEditorView *self)
{
    g_return_if_fail(SILKTEX_IS_EDITOR_VIEW(self));

    GtkTextIter start, end;
    gtk_text_buffer_get_bounds(gtk_text_view_get_buffer(GTK_TEXT_VIEW(self)), &start, &end);
    remove_highlights(self, &start, &end);
}
