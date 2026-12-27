/*
 * SilkTex - Modern LaTeX Editor
 * Copyright (C) 2026 Bela Georg Barthelmes
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Source view that also shows collaborators: a coloured caret with the
 * person's name above it, and what they wrote on a coloured background.
 */
#pragma once

#include <gtksourceview/gtksource.h>

G_BEGIN_DECLS

#define SILKTEX_TYPE_EDITOR_VIEW (silktex_editor_view_get_type())
G_DECLARE_FINAL_TYPE(SilktexEditorView, silktex_editor_view, SILKTEX, EDITOR_VIEW, GtkSourceView)

GtkWidget *silktex_editor_view_new(GtkSourceBuffer *buffer);

/* Adds or updates a cursor. It keeps its place in the text when the text around it changes.
 * name may be NULL; a negative offset leaves the cursor where it is. */
void silktex_editor_view_set_peer(SilktexEditorView *self, const char *peer_id, const char *name,
                                  const char *color, int offset);
void silktex_editor_view_remove_peer(SilktexEditorView *self, const char *peer_id);
void silktex_editor_view_remove_all_peers(SilktexEditorView *self);

/* Gives text the colour of the person who wrote it, until the highlights are cleared. */
void silktex_editor_view_highlight(SilktexEditorView *self, int offset, int length,
                                   const char *color);
gboolean silktex_editor_view_has_highlights(SilktexEditorView *self);
void silktex_editor_view_clear_highlights(SilktexEditorView *self);

G_END_DECLS
