/*
 * stacktask - a vertical task bar for labwc, a sibling of stackterm and
 * stackfolder.
 *
 * Copyright (C) 2026 Dave Kok
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation, either version 3 of the License, or (at your option)
 * any later version. See LICENSE.
 *
 * A layer-shell bar docked on the left edge of the first monitor. From the
 * top: the pinned apps (~/.stack/stacktask/pinned, one desktop file ID per
 * line), the other running apps, and a + that opens the launcher. At the
 * bottom: the parked apps, the tray (StatusNotifierItem), the clock and a
 * menu with lock, log out, restart and shut down.
 *
 * An icon can be dragged to a new place: among the pins pins it, among the
 * running apps unpins it, below the + parks it. Middle-click parks a
 * running app or brings it back; Shift+middle-click closes all its windows.
 *
 * Running windows come from the wlr-foreign-toplevel-management protocol,
 * which labwc supports.
 */

#include <gtk/gtk.h>
#include <gdk/wayland/gdkwayland.h>
#include <gio/gdesktopappinfo.h>
#include <glib/gstdio.h>
#include <gtk4-layer-shell.h>
#include <wayland-client.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"
#include <stack-ui.h>

#define APP_ID         "nl.davekok.StackTask"
#ifndef VERSION
#define VERSION "0.2.12"   /* normally set by the Makefile */
#endif
#define BAR_WIDTH      46
#define FLOAT_LEFT     16   /* every floating panel's room right of the bar */
#define ICON_SIZE      24
#define TRAY_ICON_SIZE 18
#define TILE_ICON_SIZE 48
#define SIDE_WIDTH     180
#define GRID_WIDTH     560
#define FLAT_LIMIT     20   /* categories up to this many apps get no subcategories */
#define MAX_CONTENT_HEIGHT 560
#define PLUS_SIZE      10  /* as in stackterm */
#define DOTS_WIDTH     16

#define DEFAULT_PINS \
    "firefox\n" \
    "jetbrains-phpstorm\n" \
    "nl.davekok.StackFolder\n" \
    "nl.davekok.StackTerm\n"

/* ------------------------------------------------------------------ */
/* State                                                              */

typedef struct {
    struct zwlr_foreign_toplevel_handle_v1 *handle;
    char    *title, *app_id;
    gboolean activated, minimized, has_parent, ready;
    guint64  seq, last_active;
} Win;

/* One icon in the bar: a pinned app, or an app with open windows */
typedef struct {
    char      *key;     /* desktop file ID, or "appid:<app_id>" without one */
    GAppInfo  *info;    /* NULL when no desktop file matched */
    char      *app_id;
    gboolean   pinned, used;
    gboolean   parked;  /* at the bottom, until its last window closes */
    guint64    order;   /* among the running apps, and among the parked ones */
    GPtrArray *wins;    /* Win*, not owned, oldest first */
    GtkWidget *row, *image, *badge;
} Entry;

static struct {
    GtkApplication *app;
    gboolean        started;
    GDBusConnection *bus;

    GtkWindow *bar;
    GtkWidget *pinned_box, *tasks_box, *separator, *parked_box, *tray_box, *add;
    GtkWidget *area, *drop_line;   /* the bar's content, and the line a drag shows */
    GtkWidget *clock_label, *clock_button;

    GHashTable *entries;       /* key -> Entry* (owned) */
    GList      *wins;          /* Win* (owned), oldest first */
    guint64     seq;
    GHashTable *resolve_cache; /* app_id -> desktop ID, "" for none */
    guint       refresh_id;

    GPtrArray  *pins;          /* lines of the pinned file */
    char       *pins_path;
    GHashTable *warned;
    GFileMonitor *pins_monitor;
    GAppInfoMonitor *app_monitor;

    struct wl_display *display;
    struct wl_seat    *seat;
    struct zwlr_foreign_toplevel_manager_v1 *manager;
} S;

static void launcher_toggle(void);
static void launcher_hide(void);
static void session_hide(void);
static void calendar_hide(void);
static void menu_hide(void);

/* A right-click on a button does what a left-click does */
static void on_right_click(GtkGestureClick *g, int n, double x, double y, gpointer data)
{
    (void)n; (void)x; (void)y; (void)data;
    GtkWidget *b = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g));
    g_signal_emit_by_name(b, "clicked");
}

static void add_right_click(GtkWidget *button)
{
    GtkGesture *right = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(right), GDK_BUTTON_SECONDARY);
    g_signal_connect(right, "released", G_CALLBACK(on_right_click), NULL);
    gtk_widget_add_controller(button, GTK_EVENT_CONTROLLER(right));
}

/* Before a menu or action from the bar: close the launcher and the cards */
static void hide_floating(void)
{
    menu_hide();
    launcher_hide();
    session_hide();
    calendar_hide();
}
static void launcher_mark_dirty(void);

/* ------------------------------------------------------------------ */
/* Helpers                                                            */

static char *strip_desktop(const char *id)
{
    if (g_str_has_suffix(id, ".desktop"))
        return g_strndup(id, strlen(id) - strlen(".desktop"));
    return g_strdup(id);
}

static GAppInfo *lookup_desktop(const char *id)
{
    GDesktopAppInfo *d = g_desktop_app_info_new(id);
    return d ? G_APP_INFO(d) : NULL;
}

/* Underscores in menu labels are mnemonics: double the literal ones */
static char *menu_escape(const char *s)
{
    GString *out = g_string_new(NULL);
    for (; s && *s; s++) {
        if (*s == '_')
            g_string_append_c(out, '_');
        g_string_append_c(out, *s);
    }
    return g_string_free(out, FALSE);
}

/* Popovers parented to a widget we are about to destroy */
static void unparent_popovers(GtkWidget *w)
{
    GtkWidget *c = gtk_widget_get_first_child(w);
    while (c) {
        GtkWidget *next = gtk_widget_get_next_sibling(c);
        if (GTK_IS_POPOVER(c))
            gtk_widget_unparent(c);
        c = next;
    }
}

/* ------------------------------------------------------------------ */
/* Menus: a floating card next to the icon                            */

/*
 * Context menus (app icons, tray icons, launcher tiles) show as a floating
 * card like the launcher, opening from the icon they belong to downwards.
 * The card is built from a GMenuModel: sections get a line between them, a
 * submenu opens in the card with a row to go back, a stateful boolean
 * action shows a check mark.
 */
#define MENU_GAP    8    /* from a launcher tile */
#define MENU_MARGIN 8    /* the least room to the screen edges */
#define MENU_PAD    6    /* .st-menu's padding */

static struct {
    GtkWindow    *win;
    GtkWidget    *card, *list;
    GMenuModel   *model;
    GActionGroup *group;
    char         *prefix;
    GPtrArray    *stack;    /* open submenus: GMenuModel* */
    GPtrArray    *titles;   /* and their labels */
    int           anchor_y, x;
} M;

static GdkMonitor *first_monitor(void);
static void overlay_on_monitor(GtkWindow *win);
static void menu_render(void);

/*
 * The floating panels (launcher, ⋮ card, calendar, menus) are transparent
 * windows over the whole screen with their card inside. Once shown, a panel
 * stays mapped: closing it shrinks it to one transparent pixel that lets
 * clicks through and gives up the keyboard (a full-screen surface holds a
 * lot of graphics memory). Unmapping and mapping again is what GTK and labwc
 * handle badly: GTK may commit a frame just after unmapping, which labwc
 * then refuses as a protocol error, and a fresh surface draws its first
 * frame at the wrong scale.
 */
static void panel_set_full(GtkWindow *win, gboolean full)
{
    gtk_layer_set_anchor(win, GTK_LAYER_SHELL_EDGE_LEFT, full);
    gtk_layer_set_anchor(win, GTK_LAYER_SHELL_EDGE_RIGHT, full);
    gtk_layer_set_anchor(win, GTK_LAYER_SHELL_EDGE_TOP, full);
    gtk_layer_set_anchor(win, GTK_LAYER_SHELL_EDGE_BOTTOM, full);
}

static gboolean panel_shown(GtkWindow *win);

/*
 * GTK skips a frame that draws nothing at all, so a closed panel would keep
 * showing its card. Under the card sits an area that draws nothing visible
 * but always yields a frame.
 */
static void draw_nothing(GtkDrawingArea *area, cairo_t *cr, int w, int h, gpointer data)
{
    (void)area; (void)cr; (void)w; (void)h; (void)data;
}

/* the panel's own content, wrapped on first use */
static GtkWidget *panel_content(GtkWindow *win)
{
    GtkWidget *content = g_object_get_data(G_OBJECT(win), "panel-content");
    if (content)
        return content;
    content = gtk_window_get_child(win);
    g_object_ref(content);
    gtk_window_set_child(win, NULL);
    GtkWidget *blank = gtk_drawing_area_new();
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(blank), draw_nothing, NULL, NULL);
    gtk_widget_set_can_target(blank, FALSE);
    gtk_widget_set_size_request(blank, 1, 1);
    gtk_widget_set_hexpand(blank, TRUE);
    gtk_widget_set_vexpand(blank, TRUE);
    GtkWidget *overlay = gtk_overlay_new();
    gtk_overlay_set_child(GTK_OVERLAY(overlay), blank);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), content);
    gtk_window_set_child(win, overlay);
    g_object_unref(content);
    g_object_set_data(G_OBJECT(win), "panel-content", content);
    return content;
}

static gboolean panel_shown(GtkWindow *win)
{
    return win && g_object_get_data(G_OBJECT(win), "panel-shown");
}

/* clicks reach the panel, or go through it */
static void panel_set_input(GtkWindow *win, gboolean on)
{
    GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(win));
    if (!surface)
        return;
    if (on) {
        gdk_surface_set_input_region(surface, NULL);
    } else {
        cairo_region_t *none = cairo_region_create();
        gdk_surface_set_input_region(surface, none);
        cairo_region_destroy(none);
    }
}

/* Keep the card transparent until the surface is full size again and has
 * the monitor's scale: a first frame comes at the old size, and a new
 * surface learns the scale (1.5, say) only after its first frame. */
static void on_panel_ready(GdkSurface *surface, GParamSpec *pspec, GtkWindow *win);
static void on_panel_painted(GdkFrameClock *clock, GtkWindow *win);

static void panel_reveal(GtkWindow *win)
{
    GdkSurface *surface = g_object_steal_data(G_OBJECT(win), "reveal-surface");
    if (surface) {
        g_signal_handlers_disconnect_by_func(surface, on_panel_ready, win);
        g_signal_handlers_disconnect_by_func(gdk_surface_get_frame_clock(surface),
                                             on_panel_painted, win);
    }
    guint id = GPOINTER_TO_UINT(g_object_steal_data(G_OBJECT(win), "reveal-timeout"));
    if (id)
        g_source_remove(id);
    if (panel_shown(win))
        gtk_widget_set_opacity(panel_content(win), 1.0);
}

static gboolean scale_is_right(GdkSurface *surface)
{
    GdkMonitor *m = first_monitor();
    return !surface || !m ||
           G_APPROX_VALUE(gdk_surface_get_scale(surface), gdk_monitor_get_scale(m), 0.01);
}

static gboolean panel_ready(GdkSurface *surface)
{
    GdkSurface *bar = gtk_native_get_surface(GTK_NATIVE(S.bar));
    return scale_is_right(surface) &&
           (!bar || gdk_surface_get_height(surface) == gdk_surface_get_height(bar));
}

/* the first frame after a scale change may still go into a buffer of the
 * old size; show the card from the frame after that */
static void on_panel_painted(GdkFrameClock *clock, GtkWindow *win)
{
    g_signal_handlers_disconnect_by_func(clock, on_panel_painted, win);
    panel_reveal(win);
}

static void on_panel_ready(GdkSurface *surface, GParamSpec *pspec, GtkWindow *win)
{
    (void)pspec;
    if (!panel_ready(surface))
        return;
    g_signal_handlers_disconnect_by_func(surface, on_panel_ready, win);
    GdkFrameClock *clock = gdk_surface_get_frame_clock(surface);
    g_signal_connect(clock, "after-paint", G_CALLBACK(on_panel_painted), win);
    gdk_frame_clock_request_phase(clock, GDK_FRAME_CLOCK_PHASE_PAINT);
}

/* should the scale never change after all, show it anyway */
static gboolean on_panel_reveal_timeout(gpointer win)
{
    g_object_steal_data(G_OBJECT(win), "reveal-timeout");
    panel_reveal(win);
    return G_SOURCE_REMOVE;
}

static void panel_present(GtkWindow *win)
{
    GtkWidget *child = panel_content(win);
    g_object_set_data(G_OBJECT(win), "panel-shown", GINT_TO_POINTER(1));
    gtk_widget_set_opacity(child, 0.0);
    gtk_widget_set_visible(child, TRUE);
    gtk_widget_set_can_target(child, TRUE);
    overlay_on_monitor(win);
    panel_set_full(win, TRUE);
    gtk_layer_set_keyboard_mode(win, GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
    panel_set_input(win, TRUE);
    gtk_window_present(win);
    GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(win));
    if (!surface || panel_ready(surface)) {
        gtk_widget_set_opacity(child, 1.0);
        return;
    }
    g_object_set_data(G_OBJECT(win), "reveal-surface", surface);
    g_signal_connect(surface, "notify::scale", G_CALLBACK(on_panel_ready), win);
    g_signal_connect(surface, "notify::height", G_CALLBACK(on_panel_ready), win);
    g_object_set_data(G_OBJECT(win), "reveal-timeout",
                      GUINT_TO_POINTER(g_timeout_add(250, on_panel_reveal_timeout, win)));
}

static void panel_hide(GtkWindow *win)
{
    GtkWidget *child = panel_content(win);
    g_object_set_data(G_OBJECT(win), "panel-shown", NULL);
    panel_reveal(win);
    gtk_widget_set_visible(child, FALSE);
    gtk_widget_set_can_target(child, FALSE);
    panel_set_input(win, FALSE);
    gtk_layer_set_keyboard_mode(win, GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
    gtk_window_set_default_size(win, 1, 1);
    panel_set_full(win, FALSE);
}

static gboolean menu_visible(void)
{
    return panel_shown(M.win);
}

static void menu_hide(void)
{
    if (menu_visible())
        panel_hide(M.win);
    g_clear_object(&M.model);
    g_clear_object(&M.group);
    g_clear_pointer(&M.prefix, g_free);
    if (M.stack) {
        g_ptr_array_set_size(M.stack, 0);
        g_ptr_array_set_size(M.titles, 0);
    }
}

/* "entry.window" -> "window", if it has our prefix */
static const char *menu_action_name(const char *detailed)
{
    size_t n = M.prefix ? strlen(M.prefix) : 0;
    if (detailed && n && strncmp(detailed, M.prefix, n) == 0 && detailed[n] == '.')
        return detailed + n + 1;
    return NULL;
}

/* Run the action of a menu row (or of its close icon), the menu closed first */
static void menu_activate(GObject *b)
{
    const char *name = g_object_get_data(b, "action");
    GVariant *target = g_object_get_data(b, "target");
    GActionGroup *group = M.group ? g_object_ref(M.group) : NULL;
    char *action = g_strdup(name);
    if (target)
        g_variant_ref(target);
    menu_hide();
    if (group && action)
        g_action_group_activate_action(group, action, target);
    if (target)
        g_variant_unref(target);
    g_free(action);
    if (group)
        g_object_unref(group);
}

/* The close icon lies over the row, beside it in the widget tree: a button
 * takes its clicks in the capture phase, so an icon inside the row would
 * never see one */
static void on_menu_close_pressed(GtkGestureClick *g, int n, double x, double y, gpointer data)
{
    (void)n; (void)x; (void)y; (void)data;
    gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED);
}

static void on_menu_close_released(GtkGestureClick *g, int n, double x, double y, gpointer data)
{
    (void)n; (void)x; (void)y; (void)data;
    menu_activate(G_OBJECT(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g))));
}

static void on_menu_item(GtkButton *b, gpointer data)
{
    (void)data;
    GMenuModel *sub = g_object_get_data(G_OBJECT(b), "submenu");
    if (sub) {
        g_ptr_array_add(M.stack, g_object_ref(sub));
        g_ptr_array_add(M.titles, g_strdup(g_object_get_data(G_OBJECT(b), "label")));
        menu_render();
        return;
    }
    menu_activate(G_OBJECT(b));
}

static void on_menu_back(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    g_ptr_array_remove_index(M.stack, M.stack->len - 1);
    g_ptr_array_remove_index(M.titles, M.titles->len - 1);
    menu_render();
}

static GtkWidget *menu_row(const char *label, gboolean checked, gboolean has_check_column,
                           const char *end)
{
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    if (has_check_column) {
        GtkWidget *check = gtk_image_new_from_icon_name("object-select-symbolic");
        gtk_image_set_pixel_size(GTK_IMAGE(check), 14);
        gtk_widget_set_opacity(check, checked ? 1.0 : 0.0);
        gtk_box_append(GTK_BOX(box), check);
    }
    GtkWidget *text = gtk_label_new_with_mnemonic(label);
    gtk_label_set_xalign(GTK_LABEL(text), 0);
    gtk_label_set_ellipsize(GTK_LABEL(text), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(text), 48);
    gtk_widget_set_hexpand(text, TRUE);
    gtk_box_append(GTK_BOX(box), text);
    if (end) {
        GtkWidget *e = gtk_label_new(end);
        gtk_widget_add_css_class(e, "st-menu-end");
        gtk_box_append(GTK_BOX(box), e);
    }
    GtkWidget *b = gtk_button_new();
    gtk_button_set_child(GTK_BUTTON(b), box);
    gtk_widget_add_css_class(b, "flat");
    gtk_widget_add_css_class(b, "st-action");
    gtk_widget_set_focusable(b, FALSE);
    return b;
}

/* row with a close icon over its end, which runs action with target */
static GtkWidget *menu_row_add_close(GtkWidget *row, const char *action, GVariant *target)
{
    GtkWidget *x = gtk_image_new_from_icon_name("window-close-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(x), 14);
    gtk_widget_add_css_class(x, "st-menu-close");
    gtk_widget_set_valign(x, GTK_ALIGN_CENTER);
    gtk_accessible_update_property(GTK_ACCESSIBLE(x), GTK_ACCESSIBLE_PROPERTY_LABEL, "Close window", -1);
    g_object_set_data_full(G_OBJECT(x), "action", g_strdup(action), g_free);
    if (target)
        g_object_set_data_full(G_OBJECT(x), "target", g_variant_ref(target),
                               (GDestroyNotify)g_variant_unref);
    GtkGesture *click = gtk_gesture_click_new();
    g_signal_connect(click, "pressed", G_CALLBACK(on_menu_close_pressed), NULL);
    g_signal_connect(click, "released", G_CALLBACK(on_menu_close_released), NULL);
    gtk_widget_add_controller(x, GTK_EVENT_CONTROLLER(click));
    gtk_widget_set_halign(x, GTK_ALIGN_END);
    gtk_widget_set_margin_end(x, 8);

    /* room for it at the row's end, so a long title stops short of it */
    GtkWidget *room = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_size_request(room, 16, -1);
    gtk_box_append(GTK_BOX(gtk_button_get_child(GTK_BUTTON(row))), room);

    GtkWidget *item = gtk_overlay_new();
    gtk_widget_add_css_class(item, "st-menu-row");
    gtk_overlay_set_child(GTK_OVERLAY(item), row);
    gtk_overlay_add_overlay(GTK_OVERLAY(item), x);
    return item;
}

/* Does any item in this menu (sections included) have a check mark? */
static gboolean menu_has_checks(GMenuModel *m)
{
    for (int i = 0; i < g_menu_model_get_n_items(m); i++) {
        GMenuModel *sec = g_menu_model_get_item_link(m, i, G_MENU_LINK_SECTION);
        if (sec) {
            gboolean r = menu_has_checks(sec);
            g_object_unref(sec);
            if (r)
                return TRUE;
            continue;
        }
        char *action = NULL;
        if (g_menu_model_get_item_attribute(m, i, G_MENU_ATTRIBUTE_ACTION, "s", &action)) {
            const char *name = menu_action_name(action);
            GVariant *state = name && M.group ? g_action_group_get_action_state(M.group, name) : NULL;
            g_free(action);
            if (state) {
                gboolean is_bool = g_variant_is_of_type(state, G_VARIANT_TYPE_BOOLEAN);
                g_variant_unref(state);
                if (is_bool)
                    return TRUE;
            }
        }
    }
    return FALSE;
}

static void menu_add_items(GMenuModel *m, gboolean checks, gboolean *sep)
{
    for (int i = 0; i < g_menu_model_get_n_items(m); i++) {
        GMenuModel *sec = g_menu_model_get_item_link(m, i, G_MENU_LINK_SECTION);
        if (sec) {
            *sep = TRUE;
            menu_add_items(sec, checks, sep);
            g_object_unref(sec);
            *sep = TRUE;
            continue;
        }
        if (*sep && gtk_widget_get_first_child(M.list))
            gtk_box_append(GTK_BOX(M.list), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
        *sep = FALSE;

        char *label = NULL, *action = NULL;
        g_menu_model_get_item_attribute(m, i, G_MENU_ATTRIBUTE_LABEL, "s", &label);
        g_menu_model_get_item_attribute(m, i, G_MENU_ATTRIBUTE_ACTION, "s", &action);
        GMenuModel *sub = g_menu_model_get_item_link(m, i, G_MENU_LINK_SUBMENU);
        const char *name = menu_action_name(action);

        gboolean checked = FALSE, enabled = sub != NULL;
        if (name && M.group && g_action_group_has_action(M.group, name)) {
            enabled = g_action_group_get_action_enabled(M.group, name);
            GVariant *state = g_action_group_get_action_state(M.group, name);
            if (state) {
                checked = g_variant_is_of_type(state, G_VARIANT_TYPE_BOOLEAN) &&
                          g_variant_get_boolean(state);
                g_variant_unref(state);
            }
        }
        GtkWidget *row = menu_row(label ? label : "", checked, checks, sub ? "›" : NULL);
        GtkWidget *item = row;   /* what goes in the list: the row, or it with a close icon */
        gtk_widget_set_sensitive(row, enabled);
        if (sub) {
            g_object_set_data_full(G_OBJECT(row), "submenu", sub, g_object_unref);
            g_object_set_data_full(G_OBJECT(row), "label", g_strdup(label), g_free);
        } else if (name) {
            g_object_set_data_full(G_OBJECT(row), "action", g_strdup(name), g_free);
            GVariant *target = g_menu_model_get_item_attribute_value(m, i,
                                                                     G_MENU_ATTRIBUTE_TARGET, NULL);
            if (target)
                g_object_set_data_full(G_OBJECT(row), "target", target,
                                       (GDestroyNotify)g_variant_unref);
            /* "st-close": an action (same target) for a close icon at the row's end */
            char *close = NULL;
            const char *close_name;
            if (g_menu_model_get_item_attribute(m, i, "st-close", "s", &close) &&
                (close_name = menu_action_name(close)))
                item = menu_row_add_close(row, close_name, target);
            g_free(close);
        }
        g_signal_connect(row, "clicked", G_CALLBACK(on_menu_item), NULL);
        gtk_box_append(GTK_BOX(M.list), item);
        g_free(label);
        g_free(action);
    }
}

/* Next to the icon, from its top down, but on the screen */
static void menu_place(void)
{
    int nat;
    gtk_widget_measure(M.card, GTK_ORIENTATION_VERTICAL, -1, NULL, &nat, NULL, NULL);
    int h = nat - gtk_widget_get_margin_top(M.card);
    int screen = gtk_widget_get_height(GTK_WIDGET(S.bar));
    /* the first row level with the icon, growing down; up only at the bottom */
    int top = M.anchor_y - MENU_PAD;
    top = MIN(top, screen - MENU_MARGIN - h);
    top = MAX(top, MENU_MARGIN);
    gtk_widget_set_margin_top(M.card, top);
    gtk_widget_set_margin_start(M.card, M.x);
}

static void menu_render(void)
{
    GtkWidget *c;
    while ((c = gtk_widget_get_first_child(M.list)))
        gtk_box_remove(GTK_BOX(M.list), c);
    GMenuModel *m = M.stack->len ? g_ptr_array_index(M.stack, M.stack->len - 1) : M.model;
    if (M.stack->len) {
        char *label = g_strdup_printf("‹  %s", (char *)g_ptr_array_index(M.titles,
                                                                         M.titles->len - 1));
        GtkWidget *back = menu_row(label, FALSE, FALSE, NULL);
        gtk_widget_add_css_class(back, "st-menu-back");
        g_signal_connect(back, "clicked", G_CALLBACK(on_menu_back), NULL);
        gtk_box_append(GTK_BOX(M.list), back);
        gtk_box_append(GTK_BOX(M.list), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
        g_free(label);
    }
    gboolean sep = FALSE;
    menu_add_items(m, menu_has_checks(m), &sep);
    menu_place();
}

static void on_menu_outside(GtkGestureClick *g, int n, double x, double y, gpointer data)
{
    (void)n; (void)data;
    GtkWidget *root = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g));
    GtkWidget *hit = gtk_widget_pick(root, x, y, GTK_PICK_DEFAULT);
    if (!hit || (hit != M.card && !gtk_widget_is_ancestor(hit, M.card)))
        menu_hide();
}

/* Escape goes back out of a submenu, then closes */
static gboolean on_menu_key(GtkEventControllerKey *k, guint keyval, guint code,
                            GdkModifierType mods, gpointer data)
{
    (void)k; (void)code; (void)mods; (void)data;
    if (keyval != GDK_KEY_Escape)
        return FALSE;
    if (M.stack->len)
        on_menu_back(NULL, NULL);
    else
        menu_hide();
    return TRUE;
}

static void menu_build(void)
{
    M.stack = g_ptr_array_new_with_free_func(g_object_unref);
    M.titles = g_ptr_array_new_with_free_func(g_free);
    M.win = GTK_WINDOW(gtk_window_new());
    gtk_application_add_window(S.app, M.win);
    gtk_window_set_title(M.win, "StackTask menu");
    gtk_widget_add_css_class(GTK_WIDGET(M.win), "st-launcher");
    gtk_layer_init_for_window(M.win);
    gtk_layer_set_namespace(M.win, "stacktask-menu");
    gtk_layer_set_layer(M.win, GTK_LAYER_SHELL_LAYER_OVERLAY);
    gtk_layer_set_keyboard_mode(M.win, GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
    gtk_layer_set_anchor(M.win, GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
    gtk_layer_set_anchor(M.win, GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
    gtk_layer_set_anchor(M.win, GTK_LAYER_SHELL_EDGE_TOP, TRUE);
    gtk_layer_set_anchor(M.win, GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);

    M.list = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    M.card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(M.card, "st-card");
    gtk_widget_add_css_class(M.card, "st-menu");
    gtk_widget_set_halign(M.card, GTK_ALIGN_START);
    gtk_widget_set_valign(M.card, GTK_ALIGN_START);
    gtk_box_append(GTK_BOX(M.card), M.list);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(root, TRUE);
    gtk_widget_set_vexpand(root, TRUE);
    gtk_box_append(GTK_BOX(root), M.card);
    GtkGesture *close = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(close), 0);
    g_signal_connect(close, "pressed", G_CALLBACK(on_menu_outside), NULL);
    gtk_widget_add_controller(root, GTK_EVENT_CONTROLLER(close));
    gtk_window_set_child(M.win, root);

    GtkEventController *keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_menu_key), NULL);
    gtk_widget_add_controller(GTK_WIDGET(M.win), keys);
}

/*
 * Show model as a card next to anchor: an icon in the bar, or a tile in the
 * launcher. Its actions are prefix.name in group.
 */
static void popup_menu(GtkWidget *anchor, GMenuModel *model,
                       const char *prefix, GActionGroup *group)
{
    if (!M.win)
        menu_build();
    menu_hide();
    M.model = g_object_ref(model);
    M.group = group ? g_object_ref(group) : NULL;
    M.prefix = g_strdup(prefix);

    /* the menu window spans the same height as the bar and the launcher,
     * and starts where the bar ends, as the launcher does */
    GtkWidget *root = GTK_WIDGET(gtk_widget_get_root(anchor));
    graphene_point_t p;
    if (!gtk_widget_compute_point(anchor, root,
                                  &GRAPHENE_POINT_INIT(gtk_widget_get_width(anchor), 0), &p))
        p = GRAPHENE_POINT_INIT(0, 0);
    M.anchor_y = (int)p.y;
    M.x = root == GTK_WIDGET(S.bar) ? FLOAT_LEFT : (int)p.x + MENU_GAP;

    overlay_on_monitor(M.win);
    menu_render();
    panel_present(M.win);
}

static void launch(GAppInfo *info, const char *action)
{
    if (!info)
        return;
    GdkAppLaunchContext *ctx = gdk_display_get_app_launch_context(gdk_display_get_default());
    GError *err = NULL;
    if (action)
        g_desktop_app_info_launch_action(G_DESKTOP_APP_INFO(info), action,
                                         G_APP_LAUNCH_CONTEXT(ctx));
    else if (!g_app_info_launch(info, NULL, G_APP_LAUNCH_CONTEXT(ctx), &err)) {
        g_warning("launching %s: %s", g_app_info_get_id(info), err->message);
        g_error_free(err);
    }
    g_object_unref(ctx);
}

/* A desktop action that opens a new window, if the app has one */
static const char *new_window_action(GAppInfo *info)
{
    static const char *names[] = { "new-window", "NewWindow", "new_window",
                                   "new-instance", NULL };
    const char * const *actions = g_desktop_app_info_list_actions(G_DESKTOP_APP_INFO(info));
    for (int i = 0; names[i]; i++)
        if (actions && g_strv_contains(actions, names[i]))
            return names[i];
    return NULL;
}

static void spawn(const char *cmdline)
{
    GError *err = NULL;
    if (!g_spawn_command_line_async(cmdline, &err)) {
        g_warning("%s: %s", cmdline, err->message);
        g_error_free(err);
    }
}

/* ------------------------------------------------------------------ */
/* Matching windows to desktop files                                  */

/*
 * A window's app_id normally is its desktop file ID; failing that, try it in
 * lower case, then StartupWMClass (XWayland apps such as PhpStorm report
 * their WM_CLASS), then the last part of a reverse-DNS ID.
 */
static GAppInfo *resolve_app_id(const char *app_id)
{
    if (!app_id || !*app_id)
        return NULL;
    const char *cached = g_hash_table_lookup(S.resolve_cache, app_id);
    if (cached)
        return *cached ? lookup_desktop(cached) : NULL;

    char *id = g_strconcat(app_id, ".desktop", NULL);
    GAppInfo *found = lookup_desktop(id);
    g_free(id);
    if (!found) {
        char *lower = g_ascii_strdown(app_id, -1);
        id = g_strconcat(lower, ".desktop", NULL);
        found = lookup_desktop(id);
        g_free(id);
        g_free(lower);
    }
    if (!found) {
        GList *all = g_app_info_get_all();
        for (GList *l = all; l && !found; l = l->next) {
            const char *wm = g_desktop_app_info_get_startup_wm_class(l->data);
            if (wm && g_ascii_strcasecmp(wm, app_id) == 0)
                found = g_object_ref(l->data);
        }
        for (GList *l = all; l && !found; l = l->next) {
            char *base = strip_desktop(g_app_info_get_id(l->data));
            const char *dot = strrchr(base, '.');
            if (g_ascii_strcasecmp(base, app_id) == 0 ||
                (dot && g_ascii_strcasecmp(dot + 1, app_id) == 0))
                found = g_object_ref(l->data);
            g_free(base);
        }
        g_list_free_full(all, g_object_unref);
    }
    g_hash_table_insert(S.resolve_cache, g_strdup(app_id),
                        g_strdup(found ? g_app_info_get_id(found) : ""));
    return found;
}

/* ------------------------------------------------------------------ */
/* Pinned file                                                        */

/*
 * ~/.stack/stacktask/pinned: one desktop file ID (without .desktop) per
 * line, every line ended by a newline. No comments, no empty lines.
 */
/* ~/.stack/stacktask/pinned, made once from ~/.config/stacktask/pinned: if
 * only the old one exists, it moves (both are in the home: one rename) */
static char *pins_path(void)
{
    char *stack = g_build_filename(g_get_home_dir(), ".stack", NULL);
    char *dir = g_build_filename(stack, "stacktask", NULL);
    char *path = g_build_filename(dir, "pinned", NULL);
    char *old = g_build_filename(g_get_user_config_dir(), "stacktask", "pinned", NULL);
    if (!g_file_test(path, G_FILE_TEST_EXISTS) && g_file_test(old, G_FILE_TEST_EXISTS)) {
        if (g_mkdir(stack, 0700) != 0 && errno != EEXIST)
            g_warning("%s: %s", stack, g_strerror(errno));
        else if (g_mkdir(dir, 0755) != 0 && errno != EEXIST)
            g_warning("%s: %s", dir, g_strerror(errno));
        else if (rename(old, path) != 0)
            g_warning("moving %s to %s: %s", old, path, g_strerror(errno));
    }
    g_free(old);
    g_free(dir);
    g_free(stack);
    return path;
}

static void pins_load(gboolean create)
{
    g_ptr_array_set_size(S.pins, 0);
    g_hash_table_remove_all(S.warned);

    char *data = NULL;
    gsize len = 0;
    GError *err = NULL;
    if (!g_file_get_contents(S.pins_path, &data, &len, &err)) {
        gboolean missing = g_error_matches(err, G_FILE_ERROR, G_FILE_ERROR_NOENT);
        if (!missing)
            g_warning("%s", err->message);
        g_clear_error(&err);
        if (!missing || !create)
            return;
        char *dir = g_path_get_dirname(S.pins_path);
        char *stack = g_path_get_dirname(dir);
        g_mkdir(stack, 0700);   /* ~/.stack: only its owner's */
        g_mkdir_with_parents(dir, 0755);
        g_free(stack);
        g_free(dir);
        data = g_strdup(DEFAULT_PINS);
        len = strlen(data);
        if (!g_file_set_contents(S.pins_path, data, len, &err)) {
            g_warning("%s", err->message);
            g_clear_error(&err);
        }
    }

    const char *p = data, *end = data + len;
    while (p < end) {
        const char *nl = memchr(p, '\n', end - p);
        if (!nl) {
            g_warning("%s: the last line has no newline, ignored", S.pins_path);
            break;
        }
        g_ptr_array_add(S.pins, g_strndup(p, nl - p));
        p = nl + 1;
    }
    g_free(data);
}

static void pins_save(void)
{
    GString *s = g_string_new(NULL);
    for (guint i = 0; i < S.pins->len; i++) {
        g_string_append(s, g_ptr_array_index(S.pins, i));
        g_string_append_c(s, '\n');
    }
    GError *err = NULL;
    char *dir = g_path_get_dirname(S.pins_path);
    g_mkdir_with_parents(dir, 0755);
    g_free(dir);
    if (!g_file_set_contents(S.pins_path, s->str, s->len, &err)) {
        g_warning("%s", err->message);
        g_error_free(err);
    }
    g_string_free(s, TRUE);
}

static gboolean pins_contains(const char *id)
{
    for (guint i = 0; i < S.pins->len; i++)
        if (strcmp(g_ptr_array_index(S.pins, i), id) == 0)
            return TRUE;
    return FALSE;
}

static void schedule_refresh(void);

static void pins_set(GAppInfo *info, gboolean pin)
{
    char *id = strip_desktop(g_app_info_get_id(info));
    if (pin && !pins_contains(id))
        g_ptr_array_add(S.pins, g_strdup(id));
    else if (!pin)
        for (guint i = S.pins->len; i-- > 0;)
            if (strcmp(g_ptr_array_index(S.pins, i), id) == 0)
                g_ptr_array_remove_index(S.pins, i);
    g_free(id);
    pins_save();
    schedule_refresh();
}

static void warn_once(const char *line, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
static void warn_once(const char *line, const char *fmt, ...)
{
    if (g_hash_table_contains(S.warned, line))
        return;
    g_hash_table_add(S.warned, g_strdup(line));
    va_list ap;
    va_start(ap, fmt);
    char *msg = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    g_warning("%s: %s", S.pins_path, msg);
    g_free(msg);
}

static void on_pins_changed(GFileMonitor *m, GFile *f, GFile *o,
                            GFileMonitorEvent ev, gpointer data)
{
    (void)m; (void)f; (void)o; (void)data;
    if (ev == G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT || ev == G_FILE_MONITOR_EVENT_CREATED ||
        ev == G_FILE_MONITOR_EVENT_DELETED || ev == G_FILE_MONITOR_EVENT_RENAMED ||
        ev == G_FILE_MONITOR_EVENT_MOVED_IN || ev == G_FILE_MONITOR_EVENT_MOVED_OUT) {
        pins_load(FALSE);
        schedule_refresh();
    }
}

static void on_apps_changed(GAppInfoMonitor *m, gpointer data)
{
    (void)m; (void)data;
    g_hash_table_remove_all(S.resolve_cache);
    g_hash_table_remove_all(S.warned);
    launcher_mark_dirty();
    schedule_refresh();
}

/* ------------------------------------------------------------------ */
/* Bar entries                                                        */

static void win_activate(Win *w)
{
    if (!S.seat)
        return;
    if (w->minimized)
        zwlr_foreign_toplevel_handle_v1_unset_minimized(w->handle);
    zwlr_foreign_toplevel_handle_v1_activate(w->handle, S.seat);
    wl_display_flush(S.display);
}

static Win *win_by_seq(guint64 seq)
{
    for (GList *l = S.wins; l; l = l->next)
        if (((Win *)l->data)->seq == seq)
            return l->data;
    return NULL;
}

static const char *entry_name(Entry *e)
{
    if (e->info)
        return g_app_info_get_display_name(e->info);
    return e->app_id && *e->app_id ? e->app_id : "Unknown";
}

/*
 * Click: start the app when it has no window; with one window raise it
 * (nothing when it already has focus); with several, cycle through them.
 */
static void entry_click(Entry *e)
{
    guint n = e->wins->len;
    if (n == 0) {
        launch(e->info, NULL);
        return;
    }
    int cur = -1;
    for (guint i = 0; i < n; i++)
        if (((Win *)g_ptr_array_index(e->wins, i))->activated)
            cur = i;
    if (n == 1) {
        if (cur < 0)
            win_activate(g_ptr_array_index(e->wins, 0));
        return;
    }
    if (cur >= 0) {
        win_activate(g_ptr_array_index(e->wins, (cur + 1) % n));
        return;
    }
    Win *best = g_ptr_array_index(e->wins, 0);
    for (guint i = 1; i < n; i++) {
        Win *w = g_ptr_array_index(e->wins, i);
        if (w->last_active > best->last_active)
            best = w;
    }
    win_activate(best);
}

static void entry_new_window(Entry *e)
{
    if (e->info)
        launch(e->info, new_window_action(e->info));
}

static Entry *entry_from_action(gpointer group)
{
    return g_hash_table_lookup(S.entries, g_object_get_data(group, "key"));
}

static void act_window(GSimpleAction *a, GVariant *p, gpointer group)
{
    (void)a; (void)group;
    Win *w = win_by_seq(g_variant_get_uint64(p));
    if (w)
        win_activate(w);
}

static void act_close_window(GSimpleAction *a, GVariant *p, gpointer group)
{
    (void)a; (void)group;
    Win *w = win_by_seq(g_variant_get_uint64(p));
    if (w) {
        zwlr_foreign_toplevel_handle_v1_close(w->handle);
        wl_display_flush(S.display);
    }
}

static void act_new(GSimpleAction *a, GVariant *p, gpointer group)
{
    (void)a; (void)p;
    Entry *e = entry_from_action(group);
    if (e)
        entry_new_window(e);
}

/* ------------------------------------------------------------------ */
/* Moving, parking and pinning icons                                  */

typedef enum { GROUP_PINNED, GROUP_TASKS, GROUP_PARKED } Group;

static GtkWidget *group_box(Group g)
{
    return g == GROUP_PINNED ? S.pinned_box : g == GROUP_TASKS ? S.tasks_box : S.parked_box;
}

static Group entry_group(Entry *e)
{
    return e->pinned ? GROUP_PINNED : e->parked ? GROUP_PARKED : GROUP_TASKS;
}

/* a group's entries in bar order, without skip (the array is the caller's) */
static GPtrArray *group_entries(Group g, Entry *skip)
{
    GPtrArray *a = g_ptr_array_new();
    for (GtkWidget *c = gtk_widget_get_first_child(group_box(g)); c; c = gtk_widget_get_next_sibling(c)) {
        Entry *e = g_object_get_data(G_OBJECT(c), "st-entry");
        if (e && e != skip)
            g_ptr_array_add(a, e);
    }
    return a;
}

/* its line in the pinned file, for an app with a desktop file */
static char *entry_pin_id(Entry *e)
{
    return e->info ? strip_desktop(g_app_info_get_id(e->info)) : NULL;
}

static int pins_index(const char *id)
{
    for (guint i = 0; i < S.pins->len; i++)
        if (strcmp(g_ptr_array_index(S.pins, i), id) == 0)
            return i;
    return -1;
}

static void pins_remove(const char *id)
{
    int i;
    while ((i = pins_index(id)) >= 0)
        g_ptr_array_remove_index(S.pins, i);
}

/*
 * Put e at position idx (-1: the end) of group g, idx counted without e.
 * Among the pins pins it (only an app with a desktop file), elsewhere
 * unpins it: then an app without windows leaves the bar.
 */
static void entry_place(Entry *e, Group g, int idx)
{
    char *id = entry_pin_id(e);
    if (g == GROUP_PINNED) {
        if (!id)
            return;
        GPtrArray *pinned = group_entries(GROUP_PINNED, e);
        pins_remove(id);
        guint at = S.pins->len;
        if (idx >= 0 && (guint)idx < pinned->len) {
            char *ref = entry_pin_id(g_ptr_array_index(pinned, idx));
            int r = ref ? pins_index(ref) : -1;
            if (r >= 0)
                at = r;
            g_free(ref);
        }
        g_ptr_array_insert(S.pins, at, g_strdup(id));
        g_ptr_array_free(pinned, TRUE);
        e->parked = FALSE;
        pins_save();
    } else {
        if (e->pinned && id) {
            pins_remove(id);
            pins_save();
        }
        e->parked = g == GROUP_PARKED;
        GPtrArray *list = group_entries(g, e);
        if (idx < 0 || (guint)idx > list->len)
            idx = list->len;
        g_ptr_array_insert(list, idx, e);
        for (guint i = 0; i < list->len; i++)
            ((Entry *)g_ptr_array_index(list, i))->order = ++S.seq;
        g_ptr_array_free(list, TRUE);
    }
    g_free(id);
    schedule_refresh();
}

/* e's position in its group, and the group's size */
static int entry_index(Entry *e, int *n)
{
    GPtrArray *list = group_entries(entry_group(e), NULL);
    guint i = 0;
    gboolean found = g_ptr_array_find(list, e, &i);
    *n = list->len;
    g_ptr_array_free(list, TRUE);
    return found ? (int)i : -1;
}

static void entry_close(Entry *e)
{
    for (guint i = 0; i < e->wins->len; i++)
        zwlr_foreign_toplevel_handle_v1_close(((Win *)g_ptr_array_index(e->wins, i))->handle);
    wl_display_flush(S.display);
}

static void act_pin(GSimpleAction *a, GVariant *p, gpointer group)
{
    (void)a; (void)p;
    Entry *e = entry_from_action(group);
    if (e && e->info)
        entry_place(e, e->pinned ? GROUP_TASKS : GROUP_PINNED, e->pinned ? 0 : -1);
}

static void act_park(GSimpleAction *a, GVariant *p, gpointer group)
{
    (void)a; (void)p;
    Entry *e = entry_from_action(group);
    if (e && !e->pinned)
        entry_place(e, e->parked ? GROUP_TASKS : GROUP_PARKED, -1);
}

static void act_move(GSimpleAction *a, GVariant *p, gpointer group)
{
    (void)p;
    Entry *e = entry_from_action(group);
    int n, i = e ? entry_index(e, &n) : -1;
    if (i < 0)
        return;
    const char *name = g_action_get_name(G_ACTION(a));
    int to = g_str_equal(name, "move-top") ? 0 : g_str_equal(name, "move-up") ? i - 1
           : g_str_equal(name, "move-down") ? i + 1 : -1;
    if (to >= 0 && to < n && to != i)
        entry_place(e, entry_group(e), to);
    else if (to < 0 && i < n - 1)
        entry_place(e, entry_group(e), -1);
}

static void act_close(GSimpleAction *a, GVariant *p, gpointer group)
{
    (void)a; (void)p;
    Entry *e = entry_from_action(group);
    if (e)
        entry_close(e);
}

static void entry_menu(Entry *e)
{
    GMenu *menu = g_menu_new();

    if (e->wins->len) {
        GMenu *sec = g_menu_new();
        for (guint i = 0; i < e->wins->len; i++) {
            Win *w = g_ptr_array_index(e->wins, i);
            char *label = menu_escape(w->title && *w->title ? w->title : entry_name(e));
            GMenuItem *it = g_menu_item_new(label, NULL);
            g_menu_item_set_action_and_target_value(it, "entry.window",
                                                    g_variant_new_uint64(w->seq));
            g_menu_item_set_attribute(it, "st-close", "s", "entry.close-window");
            g_menu_append_item(sec, it);
            g_object_unref(it);
            g_free(label);
        }
        g_menu_append_section(menu, NULL, G_MENU_MODEL(sec));
        g_object_unref(sec);
    }

    GMenu *sec = g_menu_new();
    if (e->info)
        g_menu_append(sec, "New window", "entry.new");
    if (!e->pinned)
        g_menu_append(sec, e->parked ? "Unpark" : "Park", "entry.park");
    if (e->info)
        g_menu_append(sec, e->pinned ? "Unpin" : "Pin", "entry.pin");
    if (e->wins->len)
        g_menu_append(sec, e->wins->len > 1 ? "Close all windows" : "Close", "entry.close");
    g_menu_append_section(menu, NULL, G_MENU_MODEL(sec));
    g_object_unref(sec);

    /* the moves last */
    GMenu *moves = g_menu_new();
    g_menu_append(moves, "Move to top", "entry.move-top");
    g_menu_append(moves, "Move up", "entry.move-up");
    g_menu_append(moves, "Move down", "entry.move-down");
    g_menu_append(moves, "Move to bottom", "entry.move-bottom");
    g_menu_append_section(menu, NULL, G_MENU_MODEL(moves));
    g_object_unref(moves);

    GSimpleActionGroup *group = g_simple_action_group_new();
    g_object_set_data_full(G_OBJECT(group), "key", g_strdup(e->key), g_free);
    const GActionEntry actions[] = {
        { .name = "window", .activate = act_window, .parameter_type = "t" },
        { .name = "close-window", .activate = act_close_window, .parameter_type = "t" },
        { .name = "new",    .activate = act_new },
        { .name = "pin",    .activate = act_pin },
        { .name = "park",   .activate = act_park },
        { .name = "move-top",    .activate = act_move },
        { .name = "move-up",     .activate = act_move },
        { .name = "move-down",   .activate = act_move },
        { .name = "move-bottom", .activate = act_move },
        { .name = "close",  .activate = act_close },
    };
    g_action_map_add_action_entries(G_ACTION_MAP(group), actions, G_N_ELEMENTS(actions), group);
    /* only the moves that do something, within the icon's own group */
    int n, i = entry_index(e, &n);
    static const char *up[] = { "move-top", "move-up" }, *down[] = { "move-down", "move-bottom" };
    for (int k = 0; k < 2; k++) {
        g_simple_action_set_enabled(G_SIMPLE_ACTION(g_action_map_lookup_action(G_ACTION_MAP(group), up[k])), i > 0);
        g_simple_action_set_enabled(G_SIMPLE_ACTION(g_action_map_lookup_action(G_ACTION_MAP(group), down[k])),
                                    i >= 0 && i < n - 1);
    }

    popup_menu(e->row, G_MENU_MODEL(menu), "entry", G_ACTION_GROUP(group));
    g_object_unref(group);
    g_object_unref(menu);
}

static void on_entry_released(GtkGestureClick *g, int n, double x, double y, Entry *e)
{
    (void)n; (void)x; (void)y;
    guint button = gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(g));
    hide_floating();
    if (button == GDK_BUTTON_PRIMARY)
        entry_click(e);
    else if (button == GDK_BUTTON_MIDDLE) {
        /* Shift: close all its windows; else park a running app, or bring it back */
        GdkModifierType mods = gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(g));
        if (mods & GDK_SHIFT_MASK)
            entry_close(e);
        else if (!e->pinned)
            entry_place(e, e->parked ? GROUP_TASKS : GROUP_PARKED, -1);
    } else if (button == GDK_BUTTON_SECONDARY)
        entry_menu(e);
}

/* A drag carries the entry's key: the entry may be gone by the drop */
static GdkContentProvider *on_entry_drag_prepare(GtkDragSource *src, double x, double y, Entry *e)
{
    (void)src; (void)x; (void)y;
    hide_floating();
    return gdk_content_provider_new_typed(G_TYPE_STRING, e->key);
}

static void on_entry_drag_begin(GtkDragSource *src, GdkDrag *drag, Entry *e)
{
    (void)drag;
    GdkPaintable *icon = gtk_widget_paintable_new(e->image);
    gtk_drag_source_set_icon(src, icon, ICON_SIZE / 2, ICON_SIZE / 2);
    g_object_unref(icon);
}

static void entry_build_row(Entry *e)
{
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(row, "st-item");

    e->image = gtk_image_new();
    gtk_image_set_pixel_size(GTK_IMAGE(e->image), ICON_SIZE);
    gtk_widget_set_halign(e->image, GTK_ALIGN_CENTER);

    e->badge = gtk_label_new(NULL);
    gtk_widget_add_css_class(e->badge, "st-badge");
    gtk_widget_set_halign(e->badge, GTK_ALIGN_END);
    gtk_widget_set_valign(e->badge, GTK_ALIGN_END);
    gtk_widget_set_visible(e->badge, FALSE);
    gtk_widget_set_can_target(e->badge, FALSE);

    GtkWidget *face = gtk_overlay_new();
    gtk_overlay_set_child(GTK_OVERLAY(face), e->image);
    gtk_overlay_add_overlay(GTK_OVERLAY(face), e->badge);
    gtk_box_append(GTK_BOX(row), face);

    GtkGesture *click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), 0);
    g_signal_connect(click, "released", G_CALLBACK(on_entry_released), e);
    gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(click));

    GtkDragSource *drag = gtk_drag_source_new();
    gtk_drag_source_set_actions(drag, GDK_ACTION_MOVE);
    g_signal_connect(drag, "prepare", G_CALLBACK(on_entry_drag_prepare), e);
    g_signal_connect(drag, "drag-begin", G_CALLBACK(on_entry_drag_begin), e);
    gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(drag));

    g_object_set_data(G_OBJECT(row), "st-entry", e);
    e->row = g_object_ref_sink(row);
}

static void entry_free(gpointer data)
{
    Entry *e = data;
    unparent_popovers(e->row);
    GtkWidget *parent = gtk_widget_get_parent(e->row);
    if (parent)
        gtk_box_remove(GTK_BOX(parent), e->row);
    g_object_unref(e->row);
    g_clear_object(&e->info);
    g_ptr_array_free(e->wins, TRUE);
    g_free(e->app_id);
    g_free(e->key);
    g_free(e);
}

static Entry *entry_get(const char *key, GAppInfo *info, const char *app_id)
{
    Entry *e = g_hash_table_lookup(S.entries, key);
    if (!e) {
        e = g_new0(Entry, 1);
        e->key = g_strdup(key);
        e->wins = g_ptr_array_new();
        e->order = ++S.seq;
        entry_build_row(e);
        g_hash_table_insert(S.entries, e->key, e);
    }
    GIcon *old = e->info ? g_app_info_get_icon(e->info) : NULL;
    GIcon *icon = info ? g_app_info_get_icon(info) : NULL;
    gboolean fresh = gtk_image_get_storage_type(GTK_IMAGE(e->image)) == GTK_IMAGE_EMPTY;
    if (info && (fresh || !old || !icon || !g_icon_equal(old, icon)))
    {
        if (icon)
            gtk_image_set_from_gicon(GTK_IMAGE(e->image), icon);
        else
            gtk_image_set_from_icon_name(GTK_IMAGE(e->image), "application-x-executable");
    }
    if (info)
        g_set_object(&e->info, info);
    if (!e->info && fresh) {
        /* an icon named after the app_id, if the theme has one; not as a
         * fallback list: GTK would take the generic icon from the first
         * theme over an app icon that only hicolor has */
        GtkIconTheme *theme = gtk_icon_theme_get_for_display(gdk_display_get_default());
        gtk_image_set_from_icon_name(GTK_IMAGE(e->image),
            app_id && *app_id && gtk_icon_theme_has_icon(theme, app_id)
                ? app_id : "application-x-executable");
    }
    if (app_id && g_strcmp0(e->app_id, app_id) != 0) {
        g_free(e->app_id);
        e->app_id = g_strdup(app_id);
    }
    return e;
}

static void entry_update(Entry *e)
{
    guint n = e->wins->len;
    gboolean active = FALSE;
    for (guint i = 0; i < n; i++) {
        Win *w = g_ptr_array_index(e->wins, i);
        active |= w->activated;
    }
    if (n > 1) {
        char num[16];
        g_snprintf(num, sizeof num, "%u", n);
        gtk_label_set_text(GTK_LABEL(e->badge), num);
    }
    gtk_widget_set_visible(e->badge, n > 1);
    if (n == 0)
        gtk_widget_add_css_class(e->row, "st-idle");
    else
        gtk_widget_remove_css_class(e->row, "st-idle");
    if (active)
        gtk_widget_add_css_class(e->row, "st-active");
    else
        gtk_widget_remove_css_class(e->row, "st-active");
}

static int cmp_order(gconstpointer a, gconstpointer b)
{
    const Entry *x = *(Entry * const *)a, *y = *(Entry * const *)b;
    return x->order < y->order ? -1 : x->order > y->order;
}

/* Put row at position after prev in box (prev NULL: first) */
static void place(GtkWidget *box, GtkWidget *row, GtkWidget *prev)
{
    GtkWidget *parent = gtk_widget_get_parent(row);
    if (parent != box) {
        if (parent)
            gtk_box_remove(GTK_BOX(parent), row);
        gtk_box_append(GTK_BOX(box), row);
    }
    gtk_box_reorder_child_after(GTK_BOX(box), row, prev);
}

/* Rebuild the list of entries from the pins and the open windows */
static gboolean refresh(gpointer data)
{
    (void)data;
    S.refresh_id = 0;

    GHashTableIter it;
    Entry *e;
    g_hash_table_iter_init(&it, S.entries);
    while (g_hash_table_iter_next(&it, NULL, (gpointer *)&e)) {
        e->used = e->pinned = FALSE;
        g_ptr_array_set_size(e->wins, 0);
    }

    GPtrArray *pinned = g_ptr_array_new();
    for (guint i = 0; i < S.pins->len; i++) {
        const char *line = g_ptr_array_index(S.pins, i);
        if (!*line) {
            warn_once(line, "line %u is empty, ignored", i + 1);
            continue;
        }
        char *id = g_strconcat(line, ".desktop", NULL);
        GAppInfo *info = lookup_desktop(id);
        g_free(id);
        if (!info) {
            warn_once(line, "no desktop file %s.desktop, ignored", line);
            continue;
        }
        e = entry_get(g_app_info_get_id(info), info, NULL);
        g_object_unref(info);
        if (e->used)
            continue;
        e->used = e->pinned = TRUE;
        e->parked = FALSE;
        g_ptr_array_add(pinned, e);
    }

    GPtrArray *running = g_ptr_array_new();
    for (GList *l = S.wins; l; l = l->next) {
        Win *w = l->data;
        if (!w->ready || w->has_parent)
            continue;
        GAppInfo *info = resolve_app_id(w->app_id);
        char *key = info ? g_strdup(g_app_info_get_id(info))
                         : g_strconcat("appid:", w->app_id ? w->app_id : "", NULL);
        e = entry_get(key, info, w->app_id);
        g_free(key);
        if (info)
            g_object_unref(info);
        g_ptr_array_add(e->wins, w);
        if (!e->used) {
            e->used = TRUE;
            g_ptr_array_add(running, e);
        }
    }
    g_ptr_array_sort(running, cmp_order);

    g_hash_table_iter_init(&it, S.entries);
    while (g_hash_table_iter_next(&it, NULL, (gpointer *)&e))
        if (!e->used)
            g_hash_table_iter_remove(&it);

    GtkWidget *prev = NULL;
    for (guint i = 0; i < pinned->len; i++) {
        e = g_ptr_array_index(pinned, i);
        place(S.pinned_box, e->row, prev);
        prev = e->row;
        entry_update(e);
    }
    prev = NULL;
    GtkWidget *parked_prev = NULL;
    guint tasks = 0;
    for (guint i = 0; i < running->len; i++) {
        e = g_ptr_array_index(running, i);
        if (e->parked) {
            place(S.parked_box, e->row, parked_prev);
            parked_prev = e->row;
        } else {
            place(S.tasks_box, e->row, prev);
            prev = e->row;
            tasks++;
        }
        entry_update(e);
    }
    gtk_widget_set_visible(S.separator, pinned->len && tasks);

    g_ptr_array_free(pinned, TRUE);
    g_ptr_array_free(running, TRUE);
    return G_SOURCE_REMOVE;
}

static void schedule_refresh(void)
{
    if (!S.refresh_id)
        S.refresh_id = g_idle_add(refresh, NULL);
}

/* ------------------------------------------------------------------ */
/* Foreign toplevels                                                  */

static void tl_title(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, const char *title)
{
    (void)h;
    Win *w = data;
    g_free(w->title);
    w->title = g_strdup(title);
}

static void tl_app_id(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, const char *app_id)
{
    (void)h;
    Win *w = data;
    g_free(w->app_id);
    w->app_id = g_strdup(app_id);
}

static void tl_output_enter(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
                            struct wl_output *o)
{
    (void)data; (void)h; (void)o;
}

static void tl_output_leave(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
                            struct wl_output *o)
{
    (void)data; (void)h; (void)o;
}

static void tl_state(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, struct wl_array *state)
{
    (void)h;
    Win *w = data;
    gboolean act = FALSE, min = FALSE;
    uint32_t *s;
    wl_array_for_each(s, state) {
        if (*s == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED)
            act = TRUE;
        else if (*s == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED)
            min = TRUE;
    }
    if (act && !w->activated)
        w->last_active = ++S.seq;
    w->activated = act;
    w->minimized = min;
}

static void tl_done(void *data, struct zwlr_foreign_toplevel_handle_v1 *h)
{
    (void)h;
    ((Win *)data)->ready = TRUE;
    schedule_refresh();
}

static void tl_closed(void *data, struct zwlr_foreign_toplevel_handle_v1 *h)
{
    Win *w = data;
    GHashTableIter it;
    Entry *e;
    g_hash_table_iter_init(&it, S.entries);
    while (g_hash_table_iter_next(&it, NULL, (gpointer *)&e))
        g_ptr_array_remove(e->wins, w);
    S.wins = g_list_remove(S.wins, w);
    zwlr_foreign_toplevel_handle_v1_destroy(h);
    g_free(w->title);
    g_free(w->app_id);
    g_free(w);
    schedule_refresh();
}

static void tl_parent(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
                      struct zwlr_foreign_toplevel_handle_v1 *parent)
{
    (void)h;
    ((Win *)data)->has_parent = parent != NULL;
}

static const struct zwlr_foreign_toplevel_handle_v1_listener toplevel_listener = {
    .title = tl_title,
    .app_id = tl_app_id,
    .output_enter = tl_output_enter,
    .output_leave = tl_output_leave,
    .state = tl_state,
    .done = tl_done,
    .closed = tl_closed,
    .parent = tl_parent,
};

static void mgr_toplevel(void *data, struct zwlr_foreign_toplevel_manager_v1 *m,
                         struct zwlr_foreign_toplevel_handle_v1 *handle)
{
    (void)data; (void)m;
    Win *w = g_new0(Win, 1);
    w->handle = handle;
    w->seq = ++S.seq;
    S.wins = g_list_append(S.wins, w);
    zwlr_foreign_toplevel_handle_v1_add_listener(handle, &toplevel_listener, w);
}

static void mgr_finished(void *data, struct zwlr_foreign_toplevel_manager_v1 *m)
{
    (void)data;
    zwlr_foreign_toplevel_manager_v1_destroy(m);
    S.manager = NULL;
}

static const struct zwlr_foreign_toplevel_manager_v1_listener manager_listener = {
    .toplevel = mgr_toplevel,
    .finished = mgr_finished,
};

static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t version)
{
    (void)data;
    if (strcmp(iface, zwlr_foreign_toplevel_manager_v1_interface.name) == 0 && !S.manager) {
        S.manager = wl_registry_bind(reg, name, &zwlr_foreign_toplevel_manager_v1_interface,
                                     MIN(version, 3));
        zwlr_foreign_toplevel_manager_v1_add_listener(S.manager, &manager_listener, NULL);
    }
}

static void reg_global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = reg_global,
    .global_remove = reg_global_remove,
};

static void toplevels_init(void)
{
    GdkDisplay *display = gdk_display_get_default();
    S.display = gdk_wayland_display_get_wl_display(GDK_WAYLAND_DISPLAY(display));
    S.seat = gdk_wayland_seat_get_wl_seat(gdk_display_get_default_seat(display));
    struct wl_registry *reg = wl_display_get_registry(S.display);
    wl_registry_add_listener(reg, &registry_listener, NULL);
    wl_display_roundtrip(S.display);
    if (!S.manager)
        g_warning("the compositor lacks wlr-foreign-toplevel-management: "
                  "running apps will not be shown");
}

/* ------------------------------------------------------------------ */
/* Tray: StatusNotifierWatcher, host and items                        */

static const char watcher_xml[] =
    "<node><interface name='org.kde.StatusNotifierWatcher'>"
    "<method name='RegisterStatusNotifierItem'><arg type='s' direction='in'/></method>"
    "<method name='RegisterStatusNotifierHost'><arg type='s' direction='in'/></method>"
    "<property name='RegisteredStatusNotifierItems' type='as' access='read'/>"
    "<property name='IsStatusNotifierHostRegistered' type='b' access='read'/>"
    "<property name='ProtocolVersion' type='i' access='read'/>"
    "<signal name='StatusNotifierItemRegistered'><arg type='s'/></signal>"
    "<signal name='StatusNotifierItemUnregistered'><arg type='s'/></signal>"
    "<signal name='StatusNotifierHostRegistered'/>"
    "<signal name='StatusNotifierHostUnregistered'/>"
    "</interface></node>";

#define WATCHER_NAME  "org.kde.StatusNotifierWatcher"
#define WATCHER_PATH  "/StatusNotifierWatcher"
#define ITEM_IFACE    "org.kde.StatusNotifierItem"

static struct {
    GHashTable *registered;  /* our watcher's items: id -> name watch */
    gboolean    host_registered;
    char       *host_name;
    GHashTable *items;       /* id -> TrayItem */
    GHashTable *theme_paths;
} T;

typedef struct {
    char *id, *service, *path, *menu_path;
    gboolean item_is_menu;
    GtkWidget *button, *image;
    guint sub, watch;
    GCancellable *cancel;
} TrayItem;

/* --- the watcher, when we own its name --- */

static void watcher_emit(const char *signal, GVariant *args)
{
    g_dbus_connection_emit_signal(S.bus, NULL, WATCHER_PATH, WATCHER_NAME, signal, args, NULL);
}

static void on_registered_vanished(GDBusConnection *c, const char *name, gpointer id)
{
    (void)c; (void)name;
    if (g_hash_table_remove(T.registered, id))
        watcher_emit("StatusNotifierItemUnregistered", g_variant_new("(s)", (char *)id));
}

static void watcher_call(GDBusConnection *c, const char *sender, const char *path,
                         const char *iface, const char *method, GVariant *params,
                         GDBusMethodInvocation *inv, gpointer data)
{
    (void)path; (void)iface; (void)data;
    const char *arg;
    g_variant_get(params, "(&s)", &arg);
    if (strcmp(method, "RegisterStatusNotifierHost") == 0) {
        T.host_registered = TRUE;
        watcher_emit("StatusNotifierHostRegistered", NULL);
        g_dbus_method_invocation_return_value(inv, NULL);
        return;
    }
    /* an object path is on the caller's connection; a bus name has the item
     * at the default path */
    const char *bus = arg[0] == '/' ? sender : arg;
    char *id = arg[0] == '/' ? g_strconcat(sender, arg, NULL)
                             : g_strconcat(arg, "/StatusNotifierItem", NULL);
    if (!g_hash_table_contains(T.registered, id)) {
        guint watch = g_bus_watch_name_on_connection(c, bus, G_BUS_NAME_WATCHER_FLAGS_NONE,
                                                     NULL, on_registered_vanished,
                                                     g_strdup(id), g_free);
        g_hash_table_insert(T.registered, g_strdup(id), GUINT_TO_POINTER(watch));
        watcher_emit("StatusNotifierItemRegistered", g_variant_new("(s)", id));
    }
    g_free(id);
    g_dbus_method_invocation_return_value(inv, NULL);
}

static GVariant *watcher_get(GDBusConnection *c, const char *sender, const char *path,
                             const char *iface, const char *prop, GError **err, gpointer data)
{
    (void)c; (void)sender; (void)path; (void)iface; (void)err; (void)data;
    if (strcmp(prop, "RegisteredStatusNotifierItems") == 0) {
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
        GHashTableIter it;
        const char *id;
        g_hash_table_iter_init(&it, T.registered);
        while (g_hash_table_iter_next(&it, (gpointer *)&id, NULL))
            g_variant_builder_add(&b, "s", id);
        return g_variant_builder_end(&b);
    }
    if (strcmp(prop, "IsStatusNotifierHostRegistered") == 0)
        return g_variant_new_boolean(T.host_registered);
    return g_variant_new_int32(0);
}

static void unwatch(gpointer watch)
{
    g_bus_unwatch_name(GPOINTER_TO_UINT(watch));
}

/* --- items --- */

static void tray_item_free(gpointer data)
{
    TrayItem *t = data;
    g_cancellable_cancel(t->cancel);
    g_object_unref(t->cancel);
    if (t->sub)
        g_dbus_connection_signal_unsubscribe(S.bus, t->sub);
    if (t->watch)
        g_bus_unwatch_name(t->watch);
    unparent_popovers(t->button);
    gtk_box_remove(GTK_BOX(S.tray_box), t->button);
    g_free(t->id);
    g_free(t->service);
    g_free(t->path);
    g_free(t->menu_path);
    g_free(t);
}

static GdkTexture *pixmap_texture(GVariant *pixmaps)
{
    if (!pixmaps || g_variant_n_children(pixmaps) == 0)
        return NULL;
    /* the smallest one at least twice our size, else the largest */
    int best = -1, best_w = 0;
    for (gsize i = 0; i < g_variant_n_children(pixmaps); i++) {
        int w, h;
        g_variant_get_child(pixmaps, i, "(ii@ay)", &w, &h, NULL);
        gboolean big = w >= TRAY_ICON_SIZE * 2;
        if (best < 0 || (big && (best_w < TRAY_ICON_SIZE * 2 || w < best_w)) ||
            (!big && best_w < TRAY_ICON_SIZE * 2 && w > best_w)) {
            best = i;
            best_w = w;
        }
    }
    int w, h;
    GVariant *bytes;
    g_variant_get_child(pixmaps, best, "(ii@ay)", &w, &h, &bytes);
    gsize n;
    const guchar *px = g_variant_get_fixed_array(bytes, &n, 1);
    GdkTexture *tex = NULL;
    if (w > 0 && h > 0 && n >= (gsize)w * h * 4) {
        /* ARGB32 in network byte order: A, R, G, B */
        GBytes *b = g_bytes_new(px, (gsize)w * h * 4);
        tex = gdk_memory_texture_new(w, h, GDK_MEMORY_A8R8G8B8, b, (gsize)w * 4);
        g_bytes_unref(b);
    }
    g_variant_unref(bytes);
    return tex;
}

static void tray_apply(TrayItem *t, GVariant *dict)
{
    const char *icon = NULL, *attention = NULL, *status = NULL, *theme_path = NULL;
    const char *menu = NULL;
    gboolean is_menu = FALSE;
    g_variant_lookup(dict, "IconName", "&s", &icon);
    g_variant_lookup(dict, "AttentionIconName", "&s", &attention);
    g_variant_lookup(dict, "Status", "&s", &status);
    g_variant_lookup(dict, "IconThemePath", "&s", &theme_path);
    g_variant_lookup(dict, "Menu", "&o", &menu);
    g_variant_lookup(dict, "ItemIsMenu", "b", &is_menu);

    g_free(t->menu_path);
    t->menu_path = menu && *menu && strcmp(menu, "/") != 0 &&
                   strcmp(menu, "/NO_DBUSMENU") != 0 ? g_strdup(menu) : NULL;
    t->item_is_menu = is_menu;

    gboolean attn = g_strcmp0(status, "NeedsAttention") == 0;
    GVariant *pix = g_variant_lookup_value(dict, attn ? "AttentionIconPixmap" : "IconPixmap",
                                           G_VARIANT_TYPE("a(iiay)"));
    if (attn && attention && *attention)
        icon = attention;

    GtkIconTheme *theme = gtk_icon_theme_get_for_display(gdk_display_get_default());
    if (theme_path && *theme_path && !g_hash_table_contains(T.theme_paths, theme_path)) {
        g_hash_table_add(T.theme_paths, g_strdup(theme_path));
        gtk_icon_theme_add_search_path(theme, theme_path);
    }

    gboolean shown = TRUE;
    GdkTexture *tex = NULL;
    if (icon && icon[0] == '/' && g_file_test(icon, G_FILE_TEST_EXISTS))
        gtk_image_set_from_file(GTK_IMAGE(t->image), icon);
    else if (icon && *icon && gtk_icon_theme_has_icon(theme, icon))
        gtk_image_set_from_icon_name(GTK_IMAGE(t->image), icon);
    else if ((tex = pixmap_texture(pix))) {
        gtk_image_set_from_paintable(GTK_IMAGE(t->image), GDK_PAINTABLE(tex));
        g_object_unref(tex);
    } else if (icon && *icon)
        gtk_image_set_from_icon_name(GTK_IMAGE(t->image), icon);
    else
        shown = FALSE;
    if (pix)
        g_variant_unref(pix);


    gtk_widget_set_visible(t->button, shown && g_strcmp0(status, "Passive") != 0);
}

static void on_tray_props(GObject *src, GAsyncResult *res, gpointer data)
{
    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (!ret) {
        if (!g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED))
            g_debug("tray item properties: %s", err->message);
        g_error_free(err);
        return;
    }
    GVariant *dict = g_variant_get_child_value(ret, 0);
    tray_apply(data, dict);
    g_variant_unref(dict);
    g_variant_unref(ret);
}

static void tray_fetch(TrayItem *t)
{
    g_dbus_connection_call(S.bus, t->service, t->path, "org.freedesktop.DBus.Properties",
                           "GetAll", g_variant_new("(s)", ITEM_IFACE),
                           G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, -1,
                           t->cancel, on_tray_props, t);
}

static void on_tray_signal(GDBusConnection *c, const char *sender, const char *path,
                           const char *iface, const char *signal, GVariant *params, gpointer data)
{
    (void)c; (void)sender; (void)path; (void)iface; (void)signal; (void)params;
    tray_fetch(data);
}

/* --- menus (com.canonical.dbusmenu) --- */

static void on_dbusmenu_activate(GSimpleAction *a, GVariant *p, gpointer group)
{
    (void)p;
    int id = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(a), "menu-id"));
    g_dbus_connection_call(S.bus, g_object_get_data(group, "service"),
                           g_object_get_data(group, "path"), "com.canonical.dbusmenu", "Event",
                           g_variant_new("(isvu)", id, "clicked", g_variant_new_int32(0),
                                         (guint32)(g_get_monotonic_time() / 1000)),
                           NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
}

static GMenu *dbusmenu_build(GVariant *children, GSimpleActionGroup *group)
{
    GMenu *menu = g_menu_new(), *section = g_menu_new();
    for (gsize i = 0; i < g_variant_n_children(children); i++) {
        GVariant *boxed = g_variant_get_child_value(children, i);
        GVariant *node = g_variant_get_variant(boxed);
        gint32 id;
        GVariant *props, *kids;
        g_variant_get(node, "(i@a{sv}@av)", &id, &props, &kids);

        gboolean visible = TRUE, enabled = TRUE;
        const char *type = NULL, *label = "", *toggle = NULL, *display = NULL;
        gint32 state = 0;
        g_variant_lookup(props, "visible", "b", &visible);
        g_variant_lookup(props, "enabled", "b", &enabled);
        g_variant_lookup(props, "type", "&s", &type);
        g_variant_lookup(props, "label", "&s", &label);
        g_variant_lookup(props, "toggle-type", "&s", &toggle);
        g_variant_lookup(props, "toggle-state", "i", &state);
        g_variant_lookup(props, "children-display", "&s", &display);

        if (!visible) {
            /* skipped */
        } else if (g_strcmp0(type, "separator") == 0) {
            if (g_menu_model_get_n_items(G_MENU_MODEL(section))) {
                g_menu_append_section(menu, NULL, G_MENU_MODEL(section));
                g_object_unref(section);
                section = g_menu_new();
            }
        } else if (g_strcmp0(display, "submenu") == 0 || g_variant_n_children(kids)) {
            GMenu *sub = dbusmenu_build(kids, group);
            g_menu_append_submenu(section, label, G_MENU_MODEL(sub));
            g_object_unref(sub);
        } else {
            char name[32], detailed[40];
            g_snprintf(name, sizeof name, "i%d", id);
            g_snprintf(detailed, sizeof detailed, "m.%s", name);
            GSimpleAction *a;
            if (g_strcmp0(toggle, "checkmark") == 0 || g_strcmp0(toggle, "radio") == 0)
                a = g_simple_action_new_stateful(name, NULL, g_variant_new_boolean(state == 1));
            else
                a = g_simple_action_new(name, NULL);
            g_simple_action_set_enabled(a, enabled);
            g_object_set_data(G_OBJECT(a), "menu-id", GINT_TO_POINTER(id));
            g_signal_connect(a, "activate", G_CALLBACK(on_dbusmenu_activate), group);
            g_action_map_add_action(G_ACTION_MAP(group), G_ACTION(a));
            g_object_unref(a);
            g_menu_append(section, label, detailed);
        }
        g_variant_unref(props);
        g_variant_unref(kids);
        g_variant_unref(node);
        g_variant_unref(boxed);
    }
    if (g_menu_model_get_n_items(G_MENU_MODEL(section)))
        g_menu_append_section(menu, NULL, G_MENU_MODEL(section));
    g_object_unref(section);
    return menu;
}

static void on_menu_layout(GObject *src, GAsyncResult *res, gpointer id)
{
    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    TrayItem *t = g_hash_table_lookup(T.items, id);
    g_free(id);
    if (!ret) {
        g_warning("tray menu: %s", err->message);
        g_error_free(err);
        return;
    }
    if (t) {
        GVariant *layout;
        g_variant_get(ret, "(u@(ia{sv}av))", NULL, &layout);
        GVariant *kids = g_variant_get_child_value(layout, 2);
        GSimpleActionGroup *group = g_simple_action_group_new();
        g_object_set_data_full(G_OBJECT(group), "service", g_strdup(t->service), g_free);
        g_object_set_data_full(G_OBJECT(group), "path", g_strdup(t->menu_path), g_free);
        GMenu *menu = dbusmenu_build(kids, group);
        popup_menu(t->button, G_MENU_MODEL(menu), "m", G_ACTION_GROUP(group));
        g_object_unref(menu);
        g_object_unref(group);
        g_variant_unref(kids);
        g_variant_unref(layout);
    }
    g_variant_unref(ret);
}

static void on_about_to_show(GObject *src, GAsyncResult *res, gpointer id)
{
    GVariant *ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, NULL);
    if (ret)
        g_variant_unref(ret);
    TrayItem *t = g_hash_table_lookup(T.items, id);
    if (!t || !t->menu_path) {
        g_free(id);
        return;
    }
    g_dbus_connection_call(S.bus, t->service, t->menu_path, "com.canonical.dbusmenu",
                           "GetLayout", g_variant_new("(ii@as)", 0, -1, g_variant_new_strv(NULL, 0)),
                           G_VARIANT_TYPE("(u(ia{sv}av))"), G_DBUS_CALL_FLAGS_NONE, -1,
                           NULL, on_menu_layout, id);
}

static void tray_show_menu(TrayItem *t)
{
    g_dbus_connection_call(S.bus, t->service, t->menu_path, "com.canonical.dbusmenu",
                           "AboutToShow", g_variant_new("(i)", 0), NULL,
                           G_DBUS_CALL_FLAGS_NONE, -1, NULL, on_about_to_show, g_strdup(t->id));
}

/* Activate is not implemented by every item (Ayatana ones only have a menu) */
static void on_activate_done(GObject *src, GAsyncResult *res, gpointer id)
{
    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    TrayItem *t = g_hash_table_lookup(T.items, id);
    if (ret)
        g_variant_unref(ret);
    else {
        if (t && t->menu_path)
            tray_show_menu(t);
        g_error_free(err);
    }
    g_free(id);
}

static void tray_call(TrayItem *t, const char *method, GVariant *args, gboolean menu_fallback)
{
    g_dbus_connection_call(S.bus, t->service, t->path, ITEM_IFACE, method, args, NULL,
                           G_DBUS_CALL_FLAGS_NONE, -1, NULL,
                           menu_fallback ? on_activate_done : NULL,
                           menu_fallback ? g_strdup(t->id) : NULL);
}

static void on_tray_released(GtkGestureClick *g, int n, double x, double y, TrayItem *t)
{
    (void)n; (void)x; (void)y;
    guint button = gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(g));
    hide_floating();
    if (button == GDK_BUTTON_PRIMARY) {
        if (t->item_is_menu && t->menu_path)
            tray_show_menu(t);
        else
            tray_call(t, "Activate", g_variant_new("(ii)", 0, 0), TRUE);
    } else if (button == GDK_BUTTON_MIDDLE) {
        tray_call(t, "SecondaryActivate", g_variant_new("(ii)", 0, 0), FALSE);
    } else if (button == GDK_BUTTON_SECONDARY) {
        if (t->menu_path)
            tray_show_menu(t);
        else
            tray_call(t, "ContextMenu", g_variant_new("(ii)", 0, 0), FALSE);
    }
}

static gboolean on_tray_scroll(GtkEventControllerScroll *c, double dx, double dy, TrayItem *t)
{
    (void)c; (void)dx;
    int delta = dy < 0 ? 1 : dy > 0 ? -1 : 0;
    if (delta)
        tray_call(t, "Scroll", g_variant_new("(is)", delta, "vertical"), FALSE);
    return TRUE;
}

static void on_item_vanished(GDBusConnection *c, const char *name, gpointer id)
{
    (void)c; (void)name;
    g_hash_table_remove(T.items, id);
}

static void tray_add(const char *id)
{
    if (g_hash_table_contains(T.items, id))
        return;
    TrayItem *t = g_new0(TrayItem, 1);
    t->id = g_strdup(id);
    const char *slash = strchr(id, '/');
    t->service = slash ? g_strndup(id, slash - id) : g_strdup(id);
    t->path = g_strdup(slash ? slash : "/StatusNotifierItem");
    t->cancel = g_cancellable_new();

    t->button = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(t->button, "st-tray-item");
    gtk_widget_set_visible(t->button, FALSE);
    t->image = gtk_image_new();
    gtk_image_set_pixel_size(GTK_IMAGE(t->image), TRAY_ICON_SIZE);
    gtk_widget_set_halign(t->image, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(t->button), t->image);
    gtk_box_append(GTK_BOX(S.tray_box), t->button);

    GtkGesture *click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), 0);
    g_signal_connect(click, "released", G_CALLBACK(on_tray_released), t);
    gtk_widget_add_controller(t->button, GTK_EVENT_CONTROLLER(click));

    GtkEventController *scroll = gtk_event_controller_scroll_new(
        GTK_EVENT_CONTROLLER_SCROLL_VERTICAL | GTK_EVENT_CONTROLLER_SCROLL_DISCRETE);
    g_signal_connect(scroll, "scroll", G_CALLBACK(on_tray_scroll), t);
    gtk_widget_add_controller(t->button, scroll);

    g_hash_table_insert(T.items, t->id, t);
    t->sub = g_dbus_connection_signal_subscribe(S.bus, t->service, ITEM_IFACE, NULL, t->path,
                                                NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                                                on_tray_signal, t, NULL);
    t->watch = g_bus_watch_name_on_connection(S.bus, t->service, G_BUS_NAME_WATCHER_FLAGS_NONE,
                                              NULL, on_item_vanished, g_strdup(id), g_free);
    tray_fetch(t);
}

/* --- the host: follows whichever watcher there is, ours or another's --- */

static void on_watcher_signal(GDBusConnection *c, const char *sender, const char *path,
                              const char *iface, const char *signal, GVariant *params,
                              gpointer data)
{
    (void)c; (void)sender; (void)path; (void)iface; (void)data;
    const char *id;
    g_variant_get(params, "(&s)", &id);
    if (strcmp(signal, "StatusNotifierItemRegistered") == 0)
        tray_add(id);
    else
        g_hash_table_remove(T.items, id);
}

static void on_watcher_items(GObject *src, GAsyncResult *res, gpointer data)
{
    (void)data;
    GVariant *ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, NULL);
    if (!ret)
        return;
    GVariant *v, *list;
    g_variant_get(ret, "(v)", &v);
    list = v;
    for (gsize i = 0; i < g_variant_n_children(list); i++) {
        const char *id;
        g_variant_get_child(list, i, "&s", &id);
        tray_add(id);
    }
    g_variant_unref(v);
    g_variant_unref(ret);
}

static void on_watcher_appeared(GDBusConnection *c, const char *name, const char *owner,
                                gpointer data)
{
    (void)name; (void)owner; (void)data;
    g_dbus_connection_call(c, WATCHER_NAME, WATCHER_PATH, WATCHER_NAME,
                           "RegisterStatusNotifierHost", g_variant_new("(s)", T.host_name),
                           NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
    g_dbus_connection_call(c, WATCHER_NAME, WATCHER_PATH, "org.freedesktop.DBus.Properties",
                           "Get", g_variant_new("(ss)", WATCHER_NAME,
                                                "RegisteredStatusNotifierItems"),
                           G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL,
                           on_watcher_items, NULL);
}

static void on_watcher_vanished(GDBusConnection *c, const char *name, gpointer data)
{
    (void)c; (void)name; (void)data;
    g_hash_table_remove_all(T.items);
}

static void tray_init(void)
{
    T.registered = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, unwatch);
    T.items = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, tray_item_free);
    T.theme_paths = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    T.host_name = g_strdup_printf("org.kde.StatusNotifierHost-%d", (int)getpid());

    static const GDBusInterfaceVTable vtable = { watcher_call, watcher_get, NULL, { 0 } };
    GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(watcher_xml, NULL);
    GError *err = NULL;
    if (!g_dbus_connection_register_object(S.bus, WATCHER_PATH, info->interfaces[0],
                                           &vtable, NULL, NULL, &err)) {
        g_warning("tray watcher: %s", err->message);
        g_error_free(err);
    }
    g_dbus_node_info_unref(info);

    /* Queued: while another panel holds the name we use its watcher, and
     * take over when it goes away */
    g_bus_own_name_on_connection(S.bus, WATCHER_NAME, G_BUS_NAME_OWNER_FLAGS_NONE,
                                 NULL, NULL, NULL, NULL);
    g_bus_own_name_on_connection(S.bus, T.host_name, G_BUS_NAME_OWNER_FLAGS_NONE,
                                 NULL, NULL, NULL, NULL);
    g_dbus_connection_signal_subscribe(S.bus, WATCHER_NAME, WATCHER_NAME,
                                       "StatusNotifierItemRegistered", WATCHER_PATH, NULL,
                                       G_DBUS_SIGNAL_FLAGS_NONE, on_watcher_signal, NULL, NULL);
    g_dbus_connection_signal_subscribe(S.bus, WATCHER_NAME, WATCHER_NAME,
                                       "StatusNotifierItemUnregistered", WATCHER_PATH, NULL,
                                       G_DBUS_SIGNAL_FLAGS_NONE, on_watcher_signal, NULL, NULL);
    g_bus_watch_name_on_connection(S.bus, WATCHER_NAME, G_BUS_NAME_WATCHER_FLAGS_NONE,
                                   on_watcher_appeared, on_watcher_vanished, NULL, NULL);
}

/* ------------------------------------------------------------------ */
/* Clock and calendar                                                 */

static gboolean clock_tick(gpointer data)
{
    (void)data;
    GDateTime *now = g_date_time_new_now_local();
    char *text = g_date_time_format(now, "%H:%M");
    gtk_label_set_text(GTK_LABEL(S.clock_label), text);
    g_free(text);
    /* wake just after the next minute starts */
    int ms = (60 - g_date_time_get_second(now)) * 1000 + 50;
    g_date_time_unref(now);
    g_timeout_add(ms, clock_tick, NULL);
    return G_SOURCE_REMOVE;
}

static void calendar_toggle(void);

static void on_clock_clicked(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    calendar_toggle();
}

static GtkWidget *clock_new(void)
{
    S.clock_label = gtk_label_new(NULL);
    S.clock_button = gtk_button_new();
    gtk_button_set_child(GTK_BUTTON(S.clock_button), S.clock_label);
    gtk_widget_add_css_class(S.clock_button, "flat");
    gtk_widget_add_css_class(S.clock_button, "st-clock");
    gtk_widget_set_focusable(S.clock_button, FALSE);
    g_signal_connect(S.clock_button, "clicked", G_CALLBACK(on_clock_clicked), NULL);
    add_right_click(S.clock_button);

    clock_tick(NULL);
    return S.clock_button;
}

/* ------------------------------------------------------------------ */
/* Session menu: lock, log out, restart, shut down                    */

/* stacklock (or gtklock, or swaylock), labwc --exit, and logind */
static void act_lock(GSimpleAction *a, GVariant *p, gpointer d)
{
    (void)a; (void)p; (void)d;
    char *path;
    if ((path = g_find_program_in_path("stacklock"))) {
        g_free(path);
        spawn("stacklock -d");
    } else if ((path = g_find_program_in_path("gtklock"))) {
        g_free(path);
        spawn("gtklock -d");
    } else if ((path = g_find_program_in_path("swaylock"))) {
        g_free(path);
        spawn("swaylock -f");
    } else
        g_warning("lock screen: no screen locker found; install stacklock");
}

static void act_logout(GSimpleAction *a, GVariant *p, gpointer d)
{
    (void)a; (void)p; (void)d;
    spawn("labwc --exit");
}

static void on_logind_done(GObject *src, GAsyncResult *res, gpointer data)
{
    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (ret)
        g_variant_unref(ret);
    if (err) {
        g_warning("%s: %s", (char *)data, err->message);
        g_error_free(err);
    }
    g_free(data);
    g_object_unref(src);  /* held until logind answered: the request must go out first */
}

/* Ask logind to reboot or power off; interactive, so polkit may ask */
static void logind(const char *method)
{
    GError *err = NULL;
    GDBusConnection *sys = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &err);
    if (!sys) {
        g_warning("%s: no system bus: %s", method, err->message);
        g_error_free(err);
        return;
    }
    g_dbus_connection_call(sys, "org.freedesktop.login1", "/org/freedesktop/login1",
                           "org.freedesktop.login1.Manager", method, g_variant_new("(b)", TRUE),
                           NULL, G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION, -1, NULL,
                           on_logind_done, g_strdup(method));
}

static void act_restart(GSimpleAction *a, GVariant *p, gpointer d)
{
    (void)a; (void)p; (void)d;
    logind("Reboot");
}

static void act_shutdown(GSimpleAction *a, GVariant *p, gpointer d)
{
    (void)a; (void)p; (void)d;
    logind("PowerOff");
}

/* Three dots in a row, in the same colour as the plus */
static void dots_draw(GtkDrawingArea *area, cairo_t *cr, int w, int h, gpointer data)
{
    (void)data;
    GdkRGBA color;
    gtk_widget_get_color(GTK_WIDGET(area), &color);
    gdk_cairo_set_source_rgba(cr, &color);
    for (int i = -1; i <= 1; i++)
        cairo_arc(cr, w / 2.0 + i * 5.0, h / 2.0, 1.5, 0, 2 * G_PI);
    cairo_fill(cr);
}

/* ------------------------------------------------------------------ */
/* Notifications: the org.freedesktop.Notifications server            */

/*
 * stacktask shows the notifications itself: pop-ups in the bottom left,
 * right of the bar, newest on top. The ⋮ card opens in the same place and
 * lists those of the last minute.
 */
#define NOTE_WINDOW_US  (60 * G_USEC_PER_SEC)
#define NOTE_TIMEOUT_MS 6000
#define MAX_POPUPS      5
#define CARD_WIDTH      360
#define CARD_LEFT       FLOAT_LEFT
#define CARD_BOTTOM     12   /* room below for the shadow */
#define SHADOW_ROOM     12   /* transparent margin in which pop-up shadows show */
#define NOTIFY_NAME     "org.freedesktop.Notifications"
#define NOTIFY_PATH     "/org/freedesktop/Notifications"

enum { CLOSE_EXPIRED = 1, CLOSE_DISMISSED = 2, CLOSE_CALLED = 3 };

typedef struct {
    guint32     id;
    gint64      time;
    char       *app, *icon, *summary, *body;
    char      **actions;      /* key, label, key, label, ... */
    int         urgency;      /* 0 low, 1 normal, 2 critical */
    int         timeout;      /* ms, 0: until dismissed */
    GdkTexture *image;
    gboolean    in_history;
    gboolean    missed;       /* came in during do not disturb, not seen yet */
    GtkWidget  *popup;        /* while shown as a pop-up */
    guint       timer;
} Note;

enum { ACT_LOCK, ACT_LOGOUT, ACT_RESTART, ACT_SHUTDOWN };

static struct {
    GQueue     notes;         /* Note* of the last minute, or missed; oldest first */
    gboolean   dnd;           /* do not disturb: no pop-ups, a dot on ⋮ instead */
    GtkWidget *dot;           /* on ⋮ while there are missed notifications */
    GtkWidget *dnd_check;
    GtkWidget *icons;         /* lock, log out, restart, shut down */
    GList     *popups;        /* Note* shown as pop-ups, oldest first */
    guint32    next_id;
    GtkWindow *popwin;
    GtkWidget *popbox;        /* the pop-ups, newest first, in */
    GtkWidget *popcard;       /* one card like the ⋮ card's */
    GtkWindow *win;           /* the ⋮ card */
    GtkWidget *card, *notes_inset, *notes_box, *notes_empty;
    guint      tick;
} P;

static GdkMonitor *first_monitor(void);
static void overlay_on_monitor(GtkWindow *win);

static void note_unref_if_unused(Note *n)
{
    if (n->in_history || n->popup)
        return;
    g_free(n->app);
    g_free(n->icon);
    g_free(n->summary);
    g_free(n->body);
    g_strfreev(n->actions);
    g_clear_object(&n->image);
    g_free(n);
}

/* Drop what is older than a minute, unless missed */
static void notes_prune(void)
{
    gint64 now = g_get_real_time();
    gboolean missed = FALSE;
    for (GList *l = P.notes.head, *next; l; l = next) {
        next = l->next;
        Note *n = l->data;
        if (n->missed) {
            missed = TRUE;
        } else if (now - n->time > NOTE_WINDOW_US) {
            g_queue_delete_link(&P.notes, l);
            n->in_history = FALSE;
            note_unref_if_unused(n);
        }
    }
    if (P.dot)
        gtk_widget_set_visible(P.dot, missed);
}

/* Bodies may hold markup (<b>, <i>, <a href>, <img>) though we do not ask
 * for it: show the text */
static char *markup_to_text(const char *s)
{
    char *text = NULL;
    if (pango_parse_markup(s, -1, 0, NULL, &text, NULL, NULL))
        return text;
    GRegex *tags = g_regex_new("<[^>]*>", 0, 0, NULL);
    text = g_regex_replace_literal(tags, s, -1, 0, "", 0, NULL);
    g_regex_unref(tags);
    return text;
}

/* image-data hint: (iiibiiay) width, height, rowstride, alpha, bits, channels, data */
static GdkTexture *image_data_texture(GVariant *v)
{
    int w, h, stride, bits, channels;
    gboolean alpha;
    GVariant *data;
    g_variant_get(v, "(iiibii@ay)", &w, &h, &stride, &alpha, &bits, &channels, &data);
    gsize len;
    const guchar *px = g_variant_get_fixed_array(data, &len, 1);
    GdkTexture *tex = NULL;
    if (w > 0 && h > 0 && bits == 8 && (channels == 3 || channels == 4) &&
        stride >= w * channels && len >= (gsize)stride * (h - 1) + (gsize)w * channels) {
        GBytes *b = g_bytes_new(px, len);
        tex = gdk_memory_texture_new(w, h, alpha ? GDK_MEMORY_R8G8B8A8 : GDK_MEMORY_R8G8B8,
                                     b, stride);
        g_bytes_unref(b);
    }
    g_variant_unref(data);
    return tex;
}

static gboolean session_visible(void)
{
    return panel_shown(P.win);
}

static void session_render_notes(void);

static void notify_emit(const char *signal, GVariant *args)
{
    g_dbus_connection_emit_signal(S.bus, NULL, NOTIFY_PATH, NOTIFY_NAME, signal, args, NULL);
}

static gboolean calendar_visible(void);

/* Pop-ups hide under the ⋮ card and the calendar, which open in their place */
static void popwin_update(void)
{
    gboolean critical = FALSE;
    for (GList *l = P.popups; l; l = l->next)
        critical |= ((Note *)l->data)->urgency == 2;
    if (critical)
        gtk_widget_add_css_class(P.popcard, "st-critical");
    else
        gtk_widget_remove_css_class(P.popcard, "st-critical");
    gtk_widget_set_visible(GTK_WIDGET(P.popwin),
                           P.popups != NULL && !session_visible() && !calendar_visible());
}

static void popup_close(Note *n, guint32 reason)
{
    if (!n->popup)
        return;
    if (n->timer)
        g_source_remove(n->timer);
    n->timer = 0;
    gtk_box_remove(GTK_BOX(P.popbox), n->popup);
    n->popup = NULL;
    P.popups = g_list_remove(P.popups, n);
    notify_emit("NotificationClosed", g_variant_new("(uu)", n->id, reason));
    popwin_update();
    note_unref_if_unused(n);
}

static gboolean on_popup_expired(gpointer data)
{
    Note *n = data;
    n->timer = 0;
    popup_close(n, CLOSE_EXPIRED);
    return G_SOURCE_REMOVE;
}

static Note *popup_by_id(guint32 id)
{
    for (GList *l = P.popups; l; l = l->next)
        if (((Note *)l->data)->id == id)
            return l->data;
    return NULL;
}

static void invoke_action(Note *n, const char *key)
{
    notify_emit("ActionInvoked", g_variant_new("(us)", n->id, key));
    popup_close(n, CLOSE_DISMISSED);
}

static gboolean has_action(Note *n, const char *key)
{
    for (int i = 0; n->actions && n->actions[i] && n->actions[i + 1]; i += 2)
        if (strcmp(n->actions[i], key) == 0)
            return TRUE;
    return FALSE;
}

static void on_action_button(GtkButton *b, gpointer data)
{
    Note *n = popup_by_id(GPOINTER_TO_UINT(data));
    if (n)
        invoke_action(n, g_object_get_data(G_OBJECT(b), "key"));
}

/* Click: the default action if there is one; any click dismisses */
static void on_popup_released(GtkGestureClick *g, int np, double x, double y, gpointer data)
{
    (void)np; (void)x; (void)y;
    Note *n = popup_by_id(GPOINTER_TO_UINT(data));
    if (!n)
        return;
    if (gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(g)) == GDK_BUTTON_PRIMARY &&
        has_action(n, "default"))
        invoke_action(n, "default");
    else
        popup_close(n, CLOSE_DISMISSED);
}

static GtkWidget *note_icon(Note *n, int size)
{
    GtkWidget *image;
    char *path = g_str_has_prefix(n->icon, "file://") ? g_filename_from_uri(n->icon, NULL, NULL)
               : n->icon[0] == '/' ? g_strdup(n->icon) : NULL;
    if (n->image) {
        image = gtk_image_new_from_paintable(GDK_PAINTABLE(n->image));
    } else if (path) {
        image = gtk_image_new_from_file(path);
    } else {
        /* GTK tries every name in a theme before the next theme: Tango's
         * fallback would beat an app icon that only hicolor has */
        GtkIconTheme *theme = gtk_icon_theme_get_for_display(gdk_display_get_default());
        image = gtk_image_new_from_icon_name(*n->icon && gtk_icon_theme_has_icon(theme, n->icon)
                                             ? n->icon : "dialog-information");
    }
    g_free(path);
    gtk_image_set_pixel_size(GTK_IMAGE(image), size);
    gtk_widget_set_valign(image, GTK_ALIGN_START);
    return image;
}

static GtkWidget *wrapped_label(const char *text, const char *css, int lines)
{
    GtkWidget *l = gtk_label_new(text);
    gtk_widget_add_css_class(l, css);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_label_set_wrap(GTK_LABEL(l), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(l), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_max_width_chars(GTK_LABEL(l), 1);  /* wrap at the card's width */
    if (lines) {
        gtk_label_set_lines(GTK_LABEL(l), lines);
        gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_END);
    }
    return l;
}

/* Icon, summary and body; a pop-up adds the action buttons, a card row the age */
static GtkWidget *note_widget(Note *n, gboolean popup, gint64 now)
{
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_add_css_class(row, "st-note");
    if (popup)
        gtk_widget_add_css_class(row, "st-popup");
    if (n->urgency == 0)
        gtk_widget_add_css_class(row, "st-low");
    else if (n->urgency == 2)
        gtk_widget_add_css_class(row, "st-critical");
    gtk_box_append(GTK_BOX(row), note_icon(n, 32));

    GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_hexpand(text, TRUE);
    gtk_box_append(GTK_BOX(text), wrapped_label(n->summary, "st-note-summary", 0));
    if (*n->body)
        gtk_box_append(GTK_BOX(text), wrapped_label(n->body, "st-note-body", popup ? 5 : 3));

    if (popup && n->actions) {
        GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        gtk_widget_set_margin_top(buttons, 6);
        for (int i = 0; n->actions[i] && n->actions[i + 1]; i += 2) {
            if (strcmp(n->actions[i], "default") == 0)
                continue;
            GtkWidget *b = gtk_button_new_with_label(n->actions[i + 1]);
            gtk_widget_add_css_class(b, "st-note-action");
            gtk_widget_set_focusable(b, FALSE);
            g_object_set_data_full(G_OBJECT(b), "key", g_strdup(n->actions[i]), g_free);
            g_signal_connect(b, "clicked", G_CALLBACK(on_action_button), GUINT_TO_POINTER(n->id));
            gtk_box_append(GTK_BOX(buttons), b);
        }
        if (gtk_widget_get_first_child(buttons))
            gtk_box_append(GTK_BOX(text), buttons);
        else
            g_object_ref_sink(buttons), g_object_unref(buttons);
    }
    gtk_box_append(GTK_BOX(row), text);

    if (popup) {
        GtkGesture *click = gtk_gesture_click_new();
        gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), 0);
        g_signal_connect(click, "released", G_CALLBACK(on_popup_released), GUINT_TO_POINTER(n->id));
        gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(click));
    } else {
        int secs = (int)((now - n->time) / G_USEC_PER_SEC);
        char age[16];
        if (secs < 5)
            g_strlcpy(age, "now", sizeof age);
        else
            g_snprintf(age, sizeof age, "%d s", secs);
        GtkWidget *when = gtk_label_new(age);
        gtk_widget_add_css_class(when, "st-note-age");
        gtk_widget_set_valign(when, GTK_ALIGN_START);
        gtk_box_append(GTK_BOX(row), when);
    }
    return row;
}

static void popup_show(Note *n)
{
    GtkWidget *old = n->popup;
    n->popup = note_widget(n, TRUE, 0);
    if (old) {
        /* replaced: same place in the stack */
        gtk_box_insert_child_after(GTK_BOX(P.popbox), n->popup, old);
        gtk_box_remove(GTK_BOX(P.popbox), old);
    } else {
        gtk_box_prepend(GTK_BOX(P.popbox), n->popup);
        P.popups = g_list_append(P.popups, n);
        if (g_list_length(P.popups) > MAX_POPUPS)
            popup_close(P.popups->data, CLOSE_EXPIRED);
    }
    if (n->timer)
        g_source_remove(n->timer);
    n->timer = n->timeout > 0 ? g_timeout_add(n->timeout, on_popup_expired, n) : 0;
    gtk_layer_set_monitor(P.popwin, first_monitor());
    popwin_update();
}

static guint32 notify(const char *app, guint32 replaces, const char *icon, const char *summary,
                      const char *body, const char **actions, GVariant *hints, int timeout)
{
    Note *n = replaces ? popup_by_id(replaces) : NULL;
    if (!n)
        for (GList *l = P.notes.head; l && replaces; l = l->next)
            if (((Note *)l->data)->id == replaces)
                n = l->data;
    if (n) {
        g_free(n->app);
        g_free(n->icon);
        g_free(n->summary);
        g_free(n->body);
        g_strfreev(n->actions);
        g_clear_object(&n->image);
    } else {
        n = g_new0(Note, 1);
        n->id = replaces ? replaces : ++P.next_id;
    }
    n->time = g_get_real_time();
    n->app = g_strdup(app);
    n->summary = g_strdup(summary);
    n->body = markup_to_text(body);
    n->actions = g_strdupv((char **)actions);
    if (n->actions && !n->actions[0])
        g_clear_pointer(&n->actions, g_strfreev);

    guchar urgency = 1;
    g_variant_lookup(hints, "urgency", "y", &urgency);
    n->urgency = urgency;

    const char *image = NULL, *entry = NULL;
    GVariant *data = g_variant_lookup_value(hints, "image-data", G_VARIANT_TYPE("(iiibiiay)"));
    if (!data)
        data = g_variant_lookup_value(hints, "image_data", G_VARIANT_TYPE("(iiibiiay)"));
    if (!data)
        data = g_variant_lookup_value(hints, "icon_data", G_VARIANT_TYPE("(iiibiiay)"));
    if (data) {
        n->image = image_data_texture(data);
        g_variant_unref(data);
    }
    if (!g_variant_lookup(hints, "image-path", "&s", &image))
        g_variant_lookup(hints, "image_path", "&s", &image);
    g_variant_lookup(hints, "desktop-entry", "&s", &entry);
    char *entry_icon = NULL;
    if (!*icon && !(image && *image) && entry && *entry) {
        char *id = g_strconcat(entry, ".desktop", NULL);
        GAppInfo *info = lookup_desktop(id);
        g_free(id);
        GIcon *gi = info ? g_app_info_get_icon(info) : NULL;
        if (G_IS_THEMED_ICON(gi))
            entry_icon = g_strdup(g_themed_icon_get_names(G_THEMED_ICON(gi))[0]);
        if (info)
            g_object_unref(info);
    }
    n->icon = entry_icon ? entry_icon : g_strdup(image && *image ? image : icon);

    /* -1: our default; critical ones stay until dismissed */
    n->timeout = timeout >= 0 ? timeout : n->urgency == 2 ? 0 : NOTE_TIMEOUT_MS;

    gboolean transient = FALSE;
    g_variant_lookup(hints, "transient", "b", &transient);
    if (!transient && !n->in_history) {
        n->in_history = TRUE;
        g_queue_push_tail(&P.notes, n);
    }
    /* do not disturb: only critical ones show; the rest wait behind the dot */
    if (P.dnd && n->urgency < 2 && !session_visible()) {
        if (n->in_history)
            n->missed = TRUE;
        if (n->popup)
            popup_close(n, CLOSE_CALLED);
    } else {
        popup_show(n);
    }
    notes_prune();
    if (session_visible())
        session_render_notes();
    return n->id;
}

static const char notify_xml[] =
    "<node><interface name='org.freedesktop.Notifications'>"
    "<method name='GetCapabilities'><arg type='as' direction='out'/></method>"
    "<method name='Notify'>"
    "<arg type='s' direction='in'/><arg type='u' direction='in'/><arg type='s' direction='in'/>"
    "<arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='as' direction='in'/>"
    "<arg type='a{sv}' direction='in'/><arg type='i' direction='in'/>"
    "<arg type='u' direction='out'/></method>"
    "<method name='CloseNotification'><arg type='u' direction='in'/></method>"
    "<method name='GetServerInformation'>"
    "<arg type='s' direction='out'/><arg type='s' direction='out'/>"
    "<arg type='s' direction='out'/><arg type='s' direction='out'/></method>"
    "<signal name='NotificationClosed'><arg type='u'/><arg type='u'/></signal>"
    "<signal name='ActionInvoked'><arg type='u'/><arg type='s'/></signal>"
    "</interface></node>";

static void notify_call(GDBusConnection *c, const char *sender, const char *path,
                        const char *iface, const char *method, GVariant *params,
                        GDBusMethodInvocation *inv, gpointer data)
{
    (void)c; (void)sender; (void)path; (void)iface; (void)data;
    if (strcmp(method, "Notify") == 0) {
        const char *app, *icon, *summary, *body;
        guint32 replaces;
        const char **actions;
        GVariant *hints;
        int timeout;
        g_variant_get(params, "(&su&s&s&s^a&s@a{sv}i)", &app, &replaces, &icon, &summary, &body,
                      &actions, &hints, &timeout);
        guint32 id = notify(app, replaces, icon, summary, body, actions, hints, timeout);
        g_free(actions);
        g_variant_unref(hints);
        g_dbus_method_invocation_return_value(inv, g_variant_new("(u)", id));
    } else if (strcmp(method, "CloseNotification") == 0) {
        guint32 id;
        g_variant_get(params, "(u)", &id);
        Note *n = popup_by_id(id);
        if (n)
            popup_close(n, CLOSE_CALLED);
        g_dbus_method_invocation_return_value(inv, NULL);
    } else if (strcmp(method, "GetCapabilities") == 0) {
        const char *caps[] = { "body", "actions", "icon-static", NULL };
        g_dbus_method_invocation_return_value(inv, g_variant_new("(^as)", caps));
    } else {
        g_dbus_method_invocation_return_value(inv,
            g_variant_new("(ssss)", "StackTask", "davekok", VERSION, "1.2"));
    }
}

static void on_notify_lost(GDBusConnection *c, const char *name, gpointer data)
{
    (void)c; (void)data;
    g_warning("%s is taken by another notification daemon: stacktask shows no notifications "
              "until it quits", name);
}

static void notify_init(void)
{
    P.popwin = GTK_WINDOW(gtk_window_new());
    gtk_application_add_window(S.app, P.popwin);
    gtk_window_set_title(P.popwin, "StackTask notifications");
    gtk_window_set_resizable(P.popwin, FALSE);  /* shrinks with its pop-ups */
    gtk_widget_add_css_class(GTK_WIDGET(P.popwin), "st-launcher");
    gtk_layer_init_for_window(P.popwin);
    gtk_layer_set_namespace(P.popwin, "stacktask-notifications");
    gtk_layer_set_layer(P.popwin, GTK_LAYER_SHELL_LAYER_TOP);
    gtk_layer_set_keyboard_mode(P.popwin, GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
    gtk_layer_set_anchor(P.popwin, GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
    gtk_layer_set_anchor(P.popwin, GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);
    /* the window reaches SHADOW_ROOM past the pop-ups, so their shadows are
     * not cut off; the pop-ups stay where the ⋮ card is */
    gtk_layer_set_margin(P.popwin, GTK_LAYER_SHELL_EDGE_LEFT, CARD_LEFT - SHADOW_ROOM);
    gtk_layer_set_margin(P.popwin, GTK_LAYER_SHELL_EDGE_BOTTOM, CARD_BOTTOM - SHADOW_ROOM);
    /* all pop-ups in one card, as the ⋮ card lists them, growing upwards */
    P.popbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *inset = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(inset, "st-inset");
    gtk_widget_add_css_class(inset, "st-notes");
    gtk_widget_set_overflow(inset, GTK_OVERFLOW_HIDDEN);
    gtk_box_append(GTK_BOX(inset), P.popbox);
    P.popcard = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(P.popcard, "st-card");
    gtk_widget_set_size_request(P.popcard, CARD_WIDTH, -1);
    gtk_widget_set_margin_start(P.popcard, SHADOW_ROOM);
    gtk_widget_set_margin_end(P.popcard, SHADOW_ROOM);
    gtk_widget_set_margin_top(P.popcard, SHADOW_ROOM);
    gtk_widget_set_margin_bottom(P.popcard, SHADOW_ROOM);
    gtk_box_append(GTK_BOX(P.popcard), inset);
    gtk_window_set_child(P.popwin, P.popcard);

    static const GDBusInterfaceVTable vtable = { notify_call, NULL, NULL, { 0 } };
    GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(notify_xml, NULL);
    GError *err = NULL;
    if (!g_dbus_connection_register_object(S.bus, NOTIFY_PATH, info->interfaces[0],
                                           &vtable, NULL, NULL, &err)) {
        g_warning("notifications: %s", err->message);
        g_error_free(err);
    }
    g_dbus_node_info_unref(info);
    /* replace another daemon if it lets us; else wait until it quits */
    g_bus_own_name_on_connection(S.bus, NOTIFY_NAME, G_BUS_NAME_OWNER_FLAGS_REPLACE,
                                 NULL, on_notify_lost, NULL, NULL);
}

/* The ⋮ card's list: newest first, each for a minute, or until seen when
 * missed during do not disturb */
static void session_render_notes(void)
{
    notes_prune();
    GtkWidget *c;
    while ((c = gtk_widget_get_first_child(P.notes_box)))
        gtk_box_remove(GTK_BOX(P.notes_box), c);
    gint64 now = g_get_real_time();
    for (GList *l = P.notes.tail; l; l = l->prev)
        gtk_box_append(GTK_BOX(P.notes_box), note_widget(l->data, FALSE, now));
    gtk_widget_set_visible(P.notes_empty, g_queue_is_empty(&P.notes));
}

static gboolean session_tick(gpointer data)
{
    (void)data;
    session_render_notes();
    return G_SOURCE_CONTINUE;
}

static void session_hide(void)
{
    if (!session_visible())
        return;
    panel_hide(P.win);
    popwin_update();  /* the pop-ups were hidden under the card */
    if (P.tick) {
        g_source_remove(P.tick);
        P.tick = 0;
    }
    /* the missed ones have been seen now */
    for (GList *l = P.notes.head; l; l = l->next)
        ((Note *)l->data)->missed = FALSE;
    notes_prune();
}

static void act_app_dnd(GSimpleAction *a, GVariant *p, gpointer d);

/* ------------------------------------------------------------------ */
/* Session icons: lock, log out, restart, shut down, at the bottom of  */
/* the launcher and of the ⋮ card                                      */

/*
 * A one-colour icon that follows the CSS colour. Taken from Adwaita: the
 * desktop's theme may only have full-colour ones, which GTK falls back to.
 */
static GtkWidget *symbolic_image(const char *icon)
{
    static GtkIconTheme *adwaita;
    if (!adwaita)
        adwaita = g_object_new(GTK_TYPE_ICON_THEME, "display", gdk_display_get_default(),
                               "theme-name", "Adwaita", NULL);
    if (!gtk_icon_theme_has_icon(adwaita, icon))
        return gtk_image_new_from_icon_name(icon);
    /* scale 2: sharp on HiDPI, scaled down on the rest */
    GtkIconPaintable *p = gtk_icon_theme_lookup_icon(adwaita, icon, NULL, 16, 2,
                                                     GTK_TEXT_DIR_NONE,
                                                     GTK_ICON_LOOKUP_FORCE_SYMBOLIC);
    GtkWidget *image = gtk_image_new_from_paintable(GDK_PAINTABLE(p));
    gtk_image_set_pixel_size(GTK_IMAGE(image), 16);
    g_object_unref(p);
    return image;
}

static GtkWidget *icon_button(const char *icon)
{
    GtkWidget *b = gtk_button_new();
    gtk_button_set_child(GTK_BUTTON(b), symbolic_image(icon));
    gtk_widget_add_css_class(b, "st-icon-btn");
    gtk_widget_set_focusable(b, FALSE);
    return b;
}

/*
 * No tooltips, as in stackterm's title bar: hovering an icon shows its
 * name in the row's hint label, left of the icons.
 */
static void on_hint_enter(GtkEventControllerMotion *c, double x, double y, gpointer label)
{
    (void)x; (void)y;
    GtkWidget *w = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(c));
    gtk_label_set_text(GTK_LABEL(label), g_object_get_data(G_OBJECT(w), "st-hint"));
    gtk_widget_set_visible(label, TRUE);
}

static void on_hint_leave(GtkEventControllerMotion *c, gpointer label)
{
    GtkWidget *w = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(c));
    if (strcmp(gtk_label_get_text(GTK_LABEL(label)), g_object_get_data(G_OBJECT(w), "st-hint")) == 0)
        gtk_widget_set_visible(label, FALSE);
}

/* text must live as long as the button (a literal) */
static void hint_attach(GtkWidget *b, GtkWidget *label, const char *text)
{
    g_object_set_data(G_OBJECT(b), "st-hint", (gpointer)text);
    GtkEventController *motion = gtk_event_controller_motion_new();
    g_signal_connect(motion, "enter", G_CALLBACK(on_hint_enter), label);
    g_signal_connect(motion, "leave", G_CALLBACK(on_hint_leave), label);
    gtk_widget_add_controller(b, motion);
}

static void on_session_icon(GtkButton *b, gpointer which)
{
    (void)b;
    hide_floating();
    switch (GPOINTER_TO_INT(which)) {
    case ACT_LOCK:     act_lock(NULL, NULL, NULL);     break;
    case ACT_LOGOUT:   act_logout(NULL, NULL, NULL);   break;
    case ACT_RESTART:  act_restart(NULL, NULL, NULL);  break;
    case ACT_SHUTDOWN: act_shutdown(NULL, NULL, NULL); break;
    }
}

static GtkWidget *session_icon(GtkWidget *label, const char *icon, const char *text, int which)
{
    GtkWidget *b = icon_button(icon);
    hint_attach(b, label, text);
    g_signal_connect(b, "clicked", G_CALLBACK(on_session_icon), GINT_TO_POINTER(which));
    return b;
}

/* Right aligned: the hint, an info icon that only tells name and version,
 * and the session icons, shut down in red */
static GtkWidget *session_icons(void)
{
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
    gtk_widget_set_halign(row, GTK_ALIGN_END);
    GtkWidget *hint = gtk_label_new("");
    gtk_widget_add_css_class(hint, "st-hint");
    gtk_widget_set_margin_end(hint, 6);
    gtk_widget_set_visible(hint, FALSE);
    g_object_set_data(G_OBJECT(row), "st-hint-label", hint);
    gtk_box_append(GTK_BOX(row), hint);
    GtkWidget *info = icon_button("help-about-symbolic");
    gtk_widget_add_css_class(info, "st-info");
    hint_attach(info, hint, "StackTask " VERSION);
    gtk_box_append(GTK_BOX(row), info);
    gtk_box_append(GTK_BOX(row), session_icon(hint, "system-lock-screen-symbolic", "Lock screen", ACT_LOCK));
    gtk_box_append(GTK_BOX(row), session_icon(hint, "system-log-out-symbolic", "Log out", ACT_LOGOUT));
    gtk_box_append(GTK_BOX(row), session_icon(hint, "system-reboot-symbolic", "Restart", ACT_RESTART));
    GtkWidget *off = session_icon(hint, "system-shutdown-symbolic", "Shut down", ACT_SHUTDOWN);
    gtk_widget_add_css_class(off, "st-danger");
    gtk_box_append(GTK_BOX(row), off);
    return row;
}

/* Opening a panel: no hint left over from the last time */
static void session_icons_reset(GtkWidget *row)
{
    gtk_widget_set_visible(g_object_get_data(G_OBJECT(row), "st-hint-label"), FALSE);
}

static void on_dnd_clicked(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    act_app_dnd(NULL, NULL, NULL);
}

static GtkWidget *dnd_button(void)
{
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *label = gtk_label_new("Do not disturb");
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_widget_set_hexpand(label, TRUE);
    P.dnd_check = gtk_image_new_from_icon_name("object-select-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(P.dnd_check), 14);
    gtk_widget_set_opacity(P.dnd_check, P.dnd ? 1.0 : 0.0);
    gtk_box_append(GTK_BOX(box), label);
    gtk_box_append(GTK_BOX(box), P.dnd_check);
    GtkWidget *b = gtk_button_new();
    gtk_button_set_child(GTK_BUTTON(b), box);
    gtk_widget_add_css_class(b, "flat");
    gtk_widget_add_css_class(b, "st-action");
    gtk_widget_set_focusable(b, FALSE);
    g_signal_connect(b, "clicked", G_CALLBACK(on_dnd_clicked), NULL);
    return b;
}

static void on_theme_clicked(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    session_hide();
    stack_ui_theme_dialog(NULL);
}

/* Theme…: the Stack theme library's dialog, a window of its own; only
 * there when the library is installed */
static GtkWidget *theme_button(void)
{
    GtkWidget *label = gtk_label_new("Theme…");
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    GtkWidget *b = gtk_button_new();
    gtk_button_set_child(GTK_BUTTON(b), label);
    gtk_widget_add_css_class(b, "flat");
    gtk_widget_add_css_class(b, "st-action");
    gtk_widget_set_focusable(b, FALSE);
    g_signal_connect(b, "clicked", G_CALLBACK(on_theme_clicked), NULL);
    return b;
}

static void on_session_outside(GtkGestureClick *g, int n, double x, double y, gpointer data)
{
    (void)n; (void)data;
    GtkWidget *root = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g));
    GtkWidget *hit = gtk_widget_pick(root, x, y, GTK_PICK_DEFAULT);
    if (!hit || (hit != P.card && !gtk_widget_is_ancestor(hit, P.card)))
        session_hide();
}

static gboolean on_session_key(GtkEventControllerKey *k, guint keyval, guint code,
                               GdkModifierType mods, gpointer data)
{
    (void)k; (void)code; (void)mods; (void)data;
    if (keyval != GDK_KEY_Escape)
        return FALSE;
    session_hide();
    return TRUE;
}

static void session_build(void)
{
    P.win = GTK_WINDOW(gtk_window_new());
    gtk_application_add_window(S.app, P.win);
    gtk_window_set_title(P.win, "StackTask session");
    gtk_widget_add_css_class(GTK_WIDGET(P.win), "st-launcher");
    gtk_layer_init_for_window(P.win);
    gtk_layer_set_namespace(P.win, "stacktask-session");
    gtk_layer_set_layer(P.win, GTK_LAYER_SHELL_LAYER_OVERLAY);
    gtk_layer_set_keyboard_mode(P.win, GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
    gtk_layer_set_anchor(P.win, GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
    gtk_layer_set_anchor(P.win, GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
    gtk_layer_set_anchor(P.win, GTK_LAYER_SHELL_EDGE_TOP, TRUE);
    gtk_layer_set_anchor(P.win, GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);

    P.notes_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    P.notes_inset = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(P.notes_inset, "st-inset");
    gtk_widget_add_css_class(P.notes_inset, "st-notes");
    gtk_widget_set_overflow(P.notes_inset, GTK_OVERFLOW_HIDDEN);
    gtk_box_append(GTK_BOX(P.notes_inset), P.notes_box);
    /* the inset stays when there are none, saying so */
    P.notes_empty = gtk_label_new("No recent notifications");
    gtk_widget_add_css_class(P.notes_empty, "st-notes-empty");
    gtk_box_append(GTK_BOX(P.notes_inset), P.notes_empty);

    /* Do not disturb right under the notifications it governs */
    GtkWidget *actions = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_append(GTK_BOX(actions), dnd_button());
    if (stack_ui_theme_has_dialog())
        gtk_box_append(GTK_BOX(actions), theme_button());
    gtk_box_append(GTK_BOX(actions), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
    P.icons = session_icons();
    gtk_box_append(GTK_BOX(actions), P.icons);

    P.card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_add_css_class(P.card, "st-card");
    gtk_widget_set_halign(P.card, GTK_ALIGN_START);
    gtk_widget_set_valign(P.card, GTK_ALIGN_END);
    gtk_widget_set_margin_start(P.card, CARD_LEFT);
    gtk_widget_set_margin_bottom(P.card, CARD_BOTTOM);
    gtk_widget_set_size_request(P.card, CARD_WIDTH, -1);
    gtk_box_append(GTK_BOX(P.card), P.notes_inset);
    gtk_box_append(GTK_BOX(P.card), actions);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(root, TRUE);
    gtk_widget_set_vexpand(root, TRUE);
    gtk_widget_set_valign(P.card, GTK_ALIGN_END);
    gtk_widget_set_vexpand(P.card, TRUE);
    gtk_box_append(GTK_BOX(root), P.card);
    GtkGesture *close = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(close), 0);
    g_signal_connect(close, "pressed", G_CALLBACK(on_session_outside), NULL);
    gtk_widget_add_controller(root, GTK_EVENT_CONTROLLER(close));
    gtk_window_set_child(P.win, root);

    GtkEventController *keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_session_key), NULL);
    gtk_widget_add_controller(GTK_WIDGET(P.win), keys);
}

static void calendar_hide(void);

static void session_toggle(void)
{
    if (session_visible()) {
        session_hide();
        return;
    }
    menu_hide();
    launcher_hide();
    calendar_hide();
    if (!P.win)
        session_build();
    overlay_on_monitor(P.win);
    session_icons_reset(P.icons);
    session_render_notes();
    panel_present(P.win);
    popwin_update();
    P.tick = g_timeout_add_seconds(1, session_tick, NULL);
}

/* ------------------------------------------------------------------ */
/* Calendar: a floating card in the same place as the ⋮ one           */

static struct {
    GtkWindow *win;
    GtkWidget *card, *calendar;
} K;

static gboolean calendar_visible(void)
{
    return panel_shown(K.win);
}

static void calendar_hide(void)
{
    if (calendar_visible()) {
        panel_hide(K.win);
        popwin_update();
    }
}

static void on_calendar_outside(GtkGestureClick *g, int n, double x, double y, gpointer data)
{
    (void)n; (void)data;
    GtkWidget *root = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g));
    GtkWidget *hit = gtk_widget_pick(root, x, y, GTK_PICK_DEFAULT);
    if (!hit || (hit != K.card && !gtk_widget_is_ancestor(hit, K.card)))
        calendar_hide();
}

static gboolean on_calendar_key(GtkEventControllerKey *k, guint keyval, guint code,
                                GdkModifierType mods, gpointer data)
{
    (void)k; (void)code; (void)mods; (void)data;
    if (keyval != GDK_KEY_Escape)
        return FALSE;
    calendar_hide();
    return TRUE;
}

static void calendar_build(void)
{
    K.win = GTK_WINDOW(gtk_window_new());
    gtk_application_add_window(S.app, K.win);
    gtk_window_set_title(K.win, "StackTask calendar");
    gtk_widget_add_css_class(GTK_WIDGET(K.win), "st-launcher");
    gtk_layer_init_for_window(K.win);
    gtk_layer_set_namespace(K.win, "stacktask-calendar");
    gtk_layer_set_layer(K.win, GTK_LAYER_SHELL_LAYER_OVERLAY);
    gtk_layer_set_keyboard_mode(K.win, GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
    gtk_layer_set_anchor(K.win, GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
    gtk_layer_set_anchor(K.win, GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
    gtk_layer_set_anchor(K.win, GTK_LAYER_SHELL_EDGE_TOP, TRUE);
    gtk_layer_set_anchor(K.win, GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);

    K.calendar = gtk_calendar_new();
    GtkWidget *inset = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(inset, "st-cal-inset");
    gtk_box_append(GTK_BOX(inset), K.calendar);

    K.card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(K.card, "st-card");
    gtk_widget_set_halign(K.card, GTK_ALIGN_START);
    gtk_widget_set_valign(K.card, GTK_ALIGN_END);
    gtk_widget_set_vexpand(K.card, TRUE);
    gtk_widget_set_margin_start(K.card, CARD_LEFT);
    gtk_widget_set_margin_bottom(K.card, CARD_BOTTOM);
    gtk_widget_set_size_request(K.card, CARD_WIDTH, -1);
    gtk_box_append(GTK_BOX(K.card), inset);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(root, TRUE);
    gtk_widget_set_vexpand(root, TRUE);
    gtk_box_append(GTK_BOX(root), K.card);
    GtkGesture *close = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(close), 0);
    g_signal_connect(close, "pressed", G_CALLBACK(on_calendar_outside), NULL);
    gtk_widget_add_controller(root, GTK_EVENT_CONTROLLER(close));
    gtk_window_set_child(K.win, root);

    GtkEventController *keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_calendar_key), NULL);
    gtk_widget_add_controller(GTK_WIDGET(K.win), keys);
}

/* Opens on today */
static void calendar_toggle(void)
{
    if (calendar_visible()) {
        calendar_hide();
        return;
    }
    menu_hide();
    launcher_hide();
    session_hide();
    if (!K.win)
        calendar_build();
    GDateTime *now = g_date_time_new_now_local();
    gtk_calendar_select_day(GTK_CALENDAR(K.calendar), now);
    g_date_time_unref(now);
    overlay_on_monitor(K.win);
    panel_present(K.win);
    popwin_update();
}

static void on_more_clicked(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    session_toggle();
}

static GtkWidget *session_button_new(void)
{
    GtkWidget *button = gtk_button_new();
    GtkWidget *dots = gtk_drawing_area_new();
    gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(dots), DOTS_WIDTH);
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(dots), PLUS_SIZE);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(dots), dots_draw, NULL, NULL);
    gtk_widget_set_halign(dots, GTK_ALIGN_CENTER);
    /* the dot, as on a StackTerm tab with new output */
    P.dot = gtk_label_new("●");
    gtk_widget_add_css_class(P.dot, "st-activity");
    gtk_widget_set_halign(P.dot, GTK_ALIGN_END);
    gtk_widget_set_valign(P.dot, GTK_ALIGN_CENTER);
    gtk_widget_set_can_target(P.dot, FALSE);
    gtk_widget_set_visible(P.dot, FALSE);
    GtkWidget *overlay = gtk_overlay_new();
    gtk_overlay_set_child(GTK_OVERLAY(overlay), dots);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), P.dot);
    gtk_button_set_child(GTK_BUTTON(button), overlay);
    gtk_widget_add_css_class(button, "flat");
    gtk_widget_add_css_class(button, "st-more");
    gtk_widget_set_focusable(button, FALSE);
    g_signal_connect(button, "clicked", G_CALLBACK(on_more_clicked), NULL);
    add_right_click(button);
    return button;
}

/* ------------------------------------------------------------------ */
/* Launcher                                                           */

typedef struct {
    const char *label, *icon, *fallback;
    const char *keys[4];
} MainCat;

/* The main categories of the desktop menu spec, in the order shown */
static const MainCat main_cats[] = {
    { "Internet",    "applications-internet",    "web-browser",         { "Network" } },
    { "Development", "applications-development", "applications-engineering", { "Development" } },
    { "Office",      "applications-office",      "x-office-document",   { "Office" } },
    { "Graphics",    "applications-graphics",    "image-x-generic",     { "Graphics" } },
    { "Multimedia",  "applications-multimedia",  "audio-x-generic",     { "AudioVideo", "Audio", "Video" } },
    { "Games",       "applications-games",       "input-gaming",        { "Game" } },
    { "Education",   "applications-education",   "accessories-dictionary", { "Education" } },
    { "Science",     "applications-science",     "applications-education", { "Science" } },
    { "Accessories", "applications-accessories", "applications-utilities", { "Utility" } },
    { "System",      "applications-system",      "utilities-terminal",  { "System" } },
    { "Settings",    "preferences-desktop",      "preferences-system",  { "Settings" } },
    { "Other",       "applications-other",       "applications-utilities", { NULL } },
};
#define N_CATS  G_N_ELEMENTS(main_cats)
#define CAT_OTHER (int)(N_CATS - 1)

/* Not subcategories: toolkits, desktops and the like */
static const char *ignored_cats[] = {
    "GTK", "GNOME", "KDE", "Qt", "XFCE", "LXQt", "LXDE", "MATE", "Java", "Motif",
    "ConsoleOnly", "Application", "Core", "GUI", "Applet", NULL
};

/* Names for the common additional categories */
static const struct { const char *cat, *label; } sub_labels[] = {
    { "TextEditor", "Text editors" }, { "IDE", "IDEs" }, { "WebBrowser", "Web browsers" },
    { "TerminalEmulator", "Terminals" }, { "FileManager", "File managers" },
    { "Email", "Email" }, { "InstantMessaging", "Chat" }, { "Chat", "Chat" },
    { "AudioVideoEditing", "Editing" }, { "Player", "Players" }, { "Recorder", "Recorders" },
    { "Monitor", "Monitors" }, { "Archiving", "Archiving" }, { "Compression", "Compression" },
    { "Debugger", "Debuggers" }, { "WebDevelopment", "Web development" },
    { "RasterGraphics", "Raster graphics" }, { "VectorGraphics", "Vector graphics" },
    { "2DGraphics", "2D graphics" }, { "3DGraphics", "3D graphics" }, { "Viewer", "Viewers" },
    { "Photography", "Photography" }, { "Scanning", "Scanning" },
    { "WordProcessor", "Word processors" }, { "Spreadsheet", "Spreadsheets" },
    { "Presentation", "Presentations" }, { "HardwareSettings", "Hardware" },
    { "DesktopSettings", "Desktop" }, { "PackageManager", "Packages" },
    { "Security", "Security" }, { "Accessibility", "Accessibility" },
    { "FileTransfer", "File transfer" }, { "P2P", "Peer to peer" },
    { "RemoteAccess", "Remote access" }, { "Documentation", "Documentation" },
    { "Calculator", "Calculators" }, { "Clock", "Clocks" }, { "Dictionary", "Dictionaries" },
    { "Emulator", "Emulators" }, { "FileTools", "File tools" }, { "Database", "Databases" },
    { "Mixer", "Mixers" }, { "Music", "Music" }, { "TV", "TV" }, { "Telephony", "Telephony" },
    { "Network", "Network" }, { "Settings", "Settings" },
};

enum { TILE_APP, TILE_CAT, TILE_SUB };

static struct {
    GtkWindow *win;
    GtkWidget *panel, *search, *side1, *side2, *list1, *list2, *flow;
    GtkWidget *search_row, *all_btn, *grid_scroll, *all_scroll, *all_list, *bottom;
    guint      all_n;     /* apps in the all-apps list so far */
    gboolean   on_all_btn; /* the pointer is over the all-apps toggle */
    GPtrArray *apps;      /* GAppInfo*, sorted by name */
    gboolean   dirty;
    gboolean   all;       /* all apps as a list, not the categories */
    int        cat;       /* -1: the category grid */
    char      *sub;
    guint      render_id;
    gboolean   syncing;
} L = { .dirty = TRUE, .cat = -1 };

static void launcher_mark_dirty(void)
{
    L.dirty = TRUE;
}

static char **app_cats(GAppInfo *info)
{
    char **cats = g_object_get_data(G_OBJECT(info), "st-cats");
    if (!cats) {
        const char *s = g_desktop_app_info_get_categories(G_DESKTOP_APP_INFO(info));
        cats = g_strsplit(s ? s : "", ";", -1);
        g_object_set_data_full(G_OBJECT(info), "st-cats", cats, (GDestroyNotify)g_strfreev);
    }
    return cats;
}

static gboolean is_main_key(const char *c)
{
    for (guint i = 0; i < N_CATS; i++)
        for (int k = 0; main_cats[i].keys[k]; k++)
            if (strcmp(main_cats[i].keys[k], c) == 0)
                return TRUE;
    return FALSE;
}

static gboolean in_cat(GAppInfo *info, int ci)
{
    char **cats = app_cats(info);
    if (ci == CAT_OTHER) {
        for (int i = 0; cats[i]; i++)
            if (*cats[i] && is_main_key(cats[i]))
                return FALSE;
        return TRUE;
    }
    for (int i = 0; cats[i]; i++)
        for (int k = 0; main_cats[ci].keys[k]; k++)
            if (strcmp(cats[i], main_cats[ci].keys[k]) == 0)
                return TRUE;
    return FALSE;
}

static gboolean is_sub(const char *c)
{
    return *c && !is_main_key(c) && !g_str_has_prefix(c, "X-") &&
           !g_strv_contains(ignored_cats, c);
}

static char *sub_label(const char *cat)
{
    for (guint i = 0; i < G_N_ELEMENTS(sub_labels); i++)
        if (strcmp(sub_labels[i].cat, cat) == 0)
            return g_strdup(sub_labels[i].label);
    /* CamelCase to words */
    GString *s = g_string_new(NULL);
    for (const char *p = cat; *p; p++) {
        if (p != cat && g_ascii_isupper(*p) && !g_ascii_isupper(p[-1]))
            g_string_append_c(s, ' ');
        g_string_append_c(s, p != cat && g_ascii_isupper(*p) && !g_ascii_isupper(p[1]) && p[1]
                             ? g_ascii_tolower(*p) : *p);
    }
    return g_string_free(s, FALSE);
}

static int cmp_label(gconstpointer a, gconstpointer b)
{
    char *x = sub_label(*(char * const *)a), *y = sub_label(*(char * const *)b);
    int r = g_utf8_collate(x, y);
    g_free(x);
    g_free(y);
    return r;
}

/* Subcategories of a category that at least two of its apps share */
static GPtrArray *subcats(int ci)
{
    GHashTable *count = g_hash_table_new(g_str_hash, g_str_equal);
    for (guint i = 0; i < L.apps->len; i++) {
        GAppInfo *info = g_ptr_array_index(L.apps, i);
        if (!in_cat(info, ci))
            continue;
        char **cats = app_cats(info);
        for (int k = 0; cats[k]; k++)
            if (is_sub(cats[k]))
                g_hash_table_insert(count, cats[k],
                    GINT_TO_POINTER(GPOINTER_TO_INT(g_hash_table_lookup(count, cats[k])) + 1));
    }
    GPtrArray *subs = g_ptr_array_new();
    GHashTableIter it;
    gpointer key, n;
    g_hash_table_iter_init(&it, count);
    while (g_hash_table_iter_next(&it, &key, &n))
        if (GPOINTER_TO_INT(n) >= 2)
            g_ptr_array_add(subs, key);
    g_hash_table_destroy(count);
    g_ptr_array_sort(subs, cmp_label);
    return subs;
}

static gboolean has_cat(GAppInfo *info, const char *cat)
{
    return g_strv_contains((const char * const *)app_cats(info), cat);
}

static gboolean has_any(GAppInfo *info, GPtrArray *subs)
{
    for (guint i = 0; i < subs->len; i++)
        if (has_cat(info, g_ptr_array_index(subs, i)))
            return TRUE;
    return FALSE;
}

static int cmp_app(gconstpointer a, gconstpointer b)
{
    return g_utf8_collate(g_app_info_get_display_name(*(GAppInfo * const *)a),
                          g_app_info_get_display_name(*(GAppInfo * const *)b));
}

static void launcher_load(void)
{
    if (L.apps)
        g_ptr_array_free(L.apps, TRUE);
    L.apps = g_ptr_array_new_with_free_func(g_object_unref);
    GList *all = g_app_info_get_all();
    for (GList *l = all; l; l = l->next)
        if (g_app_info_should_show(l->data))
            g_ptr_array_add(L.apps, g_object_ref(l->data));
    g_list_free_full(all, g_object_unref);
    g_ptr_array_sort(L.apps, cmp_app);
    L.dirty = FALSE;
}

static GIcon *cat_icon(int ci)
{
    const char *names[] = { main_cats[ci].icon, main_cats[ci].fallback, "folder" };
    return g_themed_icon_new_from_names((char **)names, 3);
}

static GtkWidget *tile_new(GIcon *icon, const char *label, int kind)
{
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_add_css_class(box, "st-tile");
    GtkWidget *image = gtk_image_new_from_gicon(icon);
    gtk_image_set_pixel_size(GTK_IMAGE(image), TILE_ICON_SIZE);
    GtkWidget *text = gtk_label_new(label);
    gtk_widget_add_css_class(text, "st-tile-label");
    gtk_label_set_wrap(GTK_LABEL(text), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(text), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_lines(GTK_LABEL(text), 2);
    gtk_label_set_ellipsize(GTK_LABEL(text), PANGO_ELLIPSIZE_END);
    gtk_label_set_justify(GTK_LABEL(text), GTK_JUSTIFY_CENTER);
    gtk_label_set_width_chars(GTK_LABEL(text), 11);
    gtk_label_set_max_width_chars(GTK_LABEL(text), 11);
    gtk_widget_set_valign(text, GTK_ALIGN_START);
    gtk_box_append(GTK_BOX(box), image);
    gtk_box_append(GTK_BOX(box), text);
    g_object_set_data(G_OBJECT(box), "kind", GINT_TO_POINTER(kind));
    return box;
}

static void add_app_tile(GAppInfo *info)
{
    GIcon *icon = g_app_info_get_icon(info);
    GIcon *fallback = icon ? NULL : g_themed_icon_new("application-x-executable");
    GtkWidget *t = tile_new(icon ? icon : fallback, g_app_info_get_display_name(info), TILE_APP);
    g_object_set_data_full(G_OBJECT(t), "app", g_object_ref(info), g_object_unref);
    gtk_flow_box_append(GTK_FLOW_BOX(L.flow), t);
    if (fallback)
        g_object_unref(fallback);
}

static void add_cat_tile(int ci)
{
    GIcon *icon = cat_icon(ci);
    GtkWidget *t = tile_new(icon, main_cats[ci].label, TILE_CAT);
    g_object_set_data(G_OBJECT(t), "cat", GINT_TO_POINTER(ci));
    gtk_flow_box_append(GTK_FLOW_BOX(L.flow), t);
    g_object_unref(icon);
}

static void add_sub_tile(const char *sub)
{
    GIcon *icon = g_themed_icon_new("folder");
    char *label = sub_label(sub);
    GtkWidget *t = tile_new(icon, label, TILE_SUB);
    g_object_set_data_full(G_OBJECT(t), "sub", g_strdup(sub), g_free);
    gtk_flow_box_append(GTK_FLOW_BOX(L.flow), t);
    g_free(label);
    g_object_unref(icon);
}

static GtkWidget *side_row(GIcon *icon, const char *label)
{
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *image = gtk_image_new_from_gicon(icon);
    gtk_image_set_pixel_size(GTK_IMAGE(image), 16);
    GtkWidget *text = gtk_label_new(label);
    gtk_label_set_xalign(GTK_LABEL(text), 0);
    gtk_label_set_ellipsize(GTK_LABEL(text), PANGO_ELLIPSIZE_END);
    gtk_box_append(GTK_BOX(box), image);
    gtk_box_append(GTK_BOX(box), text);
    GtkWidget *row = gtk_list_box_row_new();
    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
    return row;
}

/* An app in the all-apps list: the icons on the outer edges, left in the
 * left column and right in the right one, the names between them */
static void add_app_row(GAppInfo *info)
{
    GIcon *icon = g_app_info_get_icon(info);
    GIcon *fallback = icon ? NULL : g_themed_icon_new("application-x-executable");
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    GtkWidget *image = gtk_image_new_from_gicon(icon ? icon : fallback);
    gtk_image_set_pixel_size(GTK_IMAGE(image), ICON_SIZE);
    GtkWidget *text = gtk_label_new(g_app_info_get_display_name(info));
    gtk_label_set_ellipsize(GTK_LABEL(text), PANGO_ELLIPSIZE_END);
    /* the name centred in the room between the icon and the outer edge */
    gtk_label_set_xalign(GTK_LABEL(text), 0.5);
    gtk_widget_set_hexpand(text, TRUE);
    if (L.all_n++ % 2 == 0) {
        gtk_box_append(GTK_BOX(box), image);
        gtk_box_append(GTK_BOX(box), text);
    } else {
        gtk_box_append(GTK_BOX(box), text);
        gtk_box_append(GTK_BOX(box), image);
    }
    g_object_set_data_full(G_OBJECT(box), "app", g_object_ref(info), g_object_unref);
    gtk_flow_box_append(GTK_FLOW_BOX(L.all_list), box);
    if (fallback)
        g_object_unref(fallback);
}

static gboolean app_matches(GAppInfo *info, const char *q)
{
    const char *fields[] = {
        g_app_info_get_display_name(info),
        g_desktop_app_info_get_generic_name(G_DESKTOP_APP_INFO(info)),
        g_app_info_get_executable(info),
        g_app_info_get_id(info),
    };
    for (guint i = 0; i < G_N_ELEMENTS(fields); i++) {
        if (!fields[i])
            continue;
        char *f = g_utf8_casefold(fields[i], -1);
        gboolean hit = strstr(f, q) != NULL;
        g_free(f);
        if (hit)
            return TRUE;
    }
    const char * const *kw = g_desktop_app_info_get_keywords(G_DESKTOP_APP_INFO(info));
    for (int i = 0; kw && kw[i]; i++) {
        char *f = g_utf8_casefold(kw[i], -1);
        gboolean hit = strstr(f, q) != NULL;
        g_free(f);
        if (hit)
            return TRUE;
    }
    return FALSE;
}

static gboolean name_starts(GAppInfo *info, const char *q)
{
    char *f = g_utf8_casefold(g_app_info_get_display_name(info), -1);
    gboolean r = g_str_has_prefix(f, q);
    g_free(f);
    return r;
}

#define PANEL_GAP 8  /* the least room between the panel and the screen edges */
#define PANEL_PAD 8  /* .st-panel's padding */

/*
 * Float the panel next to the +, from the + downwards, but keep it on the
 * screen. The bar and the launcher span the same height.
 */
static void launcher_place(void)
{
    graphene_point_t p;
    if (!gtk_widget_compute_point(S.add, GTK_WIDGET(S.bar), &GRAPHENE_POINT_INIT(0, 0), &p))
        return;
    int nat;
    gtk_widget_measure(L.panel, GTK_ORIENTATION_VERTICAL, -1, NULL, &nat, NULL, NULL);
    int h = nat - gtk_widget_get_margin_top(L.panel) - gtk_widget_get_margin_bottom(L.panel);
    int screen = gtk_widget_get_height(GTK_WIDGET(S.bar));
    /* the search field level with the +, growing down; up only at the bottom */
    int top = (int)p.y - PANEL_PAD;
    top = MIN(top, screen - PANEL_GAP - h);
    top = MAX(top, PANEL_GAP);
    gtk_widget_set_margin_top(L.panel, top);
}

static void all_btn_hint(void);

/*
 * The launcher is as tall in every view: its content, as tall as ten rows of
 * the all-apps list, so that switching views doesn't move the panel's edges.
 * The rows' height depends on the theme's font: measure one.
 */
#define LIST_ROWS 10

static int launcher_content_height(void)
{
    int row = ICON_SIZE + 8, pad = 2 * 6;  /* .st-all: the rows' and the list's padding */
    if (L.apps && L.apps->len) {
        add_app_row(g_ptr_array_index(L.apps, 0));
        GtkWidget *child = gtk_widget_get_first_child(L.all_list);
        if (child)
            gtk_widget_measure(child, GTK_ORIENTATION_VERTICAL, -1, NULL, &row, NULL, NULL);
        gtk_flow_box_remove_all(GTK_FLOW_BOX(L.all_list));
        L.all_n = 0;
    }
    int h = LIST_ROWS * row + pad;
    /* and the whole launcher on the screen */
    int screen = gtk_widget_get_height(GTK_WIDGET(S.bar)), m, chrome = 2 * PANEL_PAD + 2 * 6 + 2 * PANEL_GAP;
    gtk_widget_measure(L.search_row, GTK_ORIENTATION_VERTICAL, -1, NULL, &m, NULL, NULL);
    chrome += m;
    gtk_widget_measure(L.bottom, GTK_ORIENTATION_VERTICAL, -1, NULL, &m, NULL, NULL);
    chrome += m;
    if (screen > 0)
        h = MIN(h, screen - chrome);
    return MAX(h, 2 * ICON_SIZE);
}

/* The search field keeps the keyboard at every level of the launcher */
static void launcher_focus_search(void)
{
    GtkWidget *f = gtk_root_get_focus(GTK_ROOT(L.win));
    if (f && (f == L.search || gtk_widget_is_ancestor(f, L.search)))
        return;
    gtk_widget_grab_focus(L.search);
    gtk_editable_set_position(GTK_EDITABLE(L.search), -1);  /* no select-all */
}

/* Is the app in the category (and subcategory) shown? */
static gboolean in_view(GAppInfo *info)
{
    if (L.all || L.cat < 0)
        return TRUE;
    return in_cat(info, L.cat) && (!L.sub || has_cat(info, L.sub));
}

static gboolean launcher_render(gpointer data)
{
    (void)data;
    L.render_id = 0;
    if (!L.apps)  /* not loaded until the first opening */
        return G_SOURCE_REMOVE;
    L.syncing = TRUE;
    gtk_flow_box_remove_all(GTK_FLOW_BOX(L.flow));
    gtk_list_box_remove_all(GTK_LIST_BOX(L.list1));
    gtk_list_box_remove_all(GTK_LIST_BOX(L.list2));
    gtk_flow_box_remove_all(GTK_FLOW_BOX(L.all_list));
    L.all_n = 0;

    int h = launcher_content_height();
    GtkWidget *fixed[] = { L.grid_scroll, L.all_scroll, L.side1, L.side2 };
    for (guint i = 0; i < G_N_ELEMENTS(fixed); i++) {
        gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(fixed[i]), h);
        gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(fixed[i]), h);
    }

    const char *text = gtk_editable_get_text(GTK_EDITABLE(L.search));
    gboolean searching = text && *text;
    gtk_widget_set_visible(L.grid_scroll, !L.all);
    gtk_widget_set_visible(L.all_scroll, L.all);

    /* in a category: the categories down the side, also while searching */
    GPtrArray *subs = NULL;
    if (!L.all && L.cat >= 0) {
        for (guint ci = 0; ci < N_CATS; ci++) {
            gboolean any = FALSE;
            for (guint i = 0; i < L.apps->len && !any; i++)
                any = in_cat(g_ptr_array_index(L.apps, i), ci);
            if (!any)
                continue;
            GIcon *icon = cat_icon(ci);
            GtkWidget *row = side_row(icon, main_cats[ci].label);
            g_object_unref(icon);
            g_object_set_data(G_OBJECT(row), "cat", GINT_TO_POINTER(ci));
            gtk_list_box_append(GTK_LIST_BOX(L.list1), row);
            if ((int)ci == L.cat)
                gtk_list_box_select_row(GTK_LIST_BOX(L.list1), GTK_LIST_BOX_ROW(row));
        }

        subs = subcats(L.cat);
        /* a small category shows all its apps at once */
        guint total = 0;
        for (guint i = 0; i < L.apps->len; i++)
            total += in_cat(g_ptr_array_index(L.apps, i), L.cat);
        if (total <= FLAT_LIMIT)
            g_ptr_array_set_size(subs, 0);
        if (L.sub && !g_ptr_array_find_with_equal_func(subs, L.sub, g_str_equal, NULL))
            g_clear_pointer(&L.sub, g_free);

        if (L.sub) {
            GIcon *folder = g_themed_icon_new("folder");
            for (guint i = 0; i < subs->len; i++) {
                const char *sub = g_ptr_array_index(subs, i);
                char *label = sub_label(sub);
                GtkWidget *row = side_row(folder, label);
                g_free(label);
                g_object_set_data_full(G_OBJECT(row), "sub", g_strdup(sub), g_free);
                gtk_list_box_append(GTK_LIST_BOX(L.list2), row);
                if (strcmp(sub, L.sub) == 0)
                    gtk_list_box_select_row(GTK_LIST_BOX(L.list2), GTK_LIST_BOX_ROW(row));
            }
            g_object_unref(folder);
        }
    }
    gtk_widget_set_visible(L.side1, !L.all && L.cat >= 0);
    gtk_widget_set_visible(L.side2, !L.all && L.cat >= 0 && L.sub);

    if (searching || L.all) {
        /* in a category, only its apps */
        char *q = searching ? g_utf8_casefold(text, -1) : NULL;
        GPtrArray *found = g_ptr_array_new();
        /* names starting with the text first */
        for (int pass = 0; pass < (q ? 2 : 1); pass++)
            for (guint i = 0; i < L.apps->len; i++) {
                GAppInfo *info = g_ptr_array_index(L.apps, i);
                if (in_view(info) &&
                    (!q || (app_matches(info, q) && name_starts(info, q) == (pass == 0))))
                    g_ptr_array_add(found, info);
            }
        g_free(q);
        if (L.all) {
            /* top down: the first half in the left column, the rest in the
             * right; the flow box fills row by row */
            guint half = (found->len + 1) / 2;
            for (guint r = 0; r < half; r++) {
                add_app_row(g_ptr_array_index(found, r));
                if (r + half < found->len)
                    add_app_row(g_ptr_array_index(found, r + half));
            }
        } else {
            for (guint i = 0; i < found->len; i++)
                add_app_tile(g_ptr_array_index(found, i));
        }
        g_ptr_array_free(found, TRUE);
    } else if (L.cat < 0) {
        for (guint ci = 0; ci < N_CATS; ci++)
            for (guint i = 0; i < L.apps->len; i++)
                if (in_cat(g_ptr_array_index(L.apps, i), ci)) {
                    add_cat_tile(ci);
                    break;
                }
    } else if (!L.sub) {
        for (guint i = 0; i < subs->len; i++)
            add_sub_tile(g_ptr_array_index(subs, i));
        for (guint i = 0; i < L.apps->len; i++) {
            GAppInfo *info = g_ptr_array_index(L.apps, i);
            if (in_cat(info, L.cat) && !has_any(info, subs))
                add_app_tile(info);
        }
    } else {
        for (guint i = 0; i < L.apps->len; i++) {
            GAppInfo *info = g_ptr_array_index(L.apps, i);
            if (in_view(info))
                add_app_tile(info);
        }
    }
    if (subs)
        g_ptr_array_free(subs, TRUE);
    all_btn_hint();
    launcher_focus_search();
    L.syncing = FALSE;
    launcher_place();
    return G_SOURCE_REMOVE;
}

/* Rendering removes the tile or row being clicked: do it after the click */
static void launcher_render_later(void)
{
    if (!L.render_id)
        L.render_id = g_idle_add(launcher_render, NULL);
}

static void launcher_hide(void)
{
    if (panel_shown(L.win))
        panel_hide(L.win);
}

static void launcher_go(int cat, const char *sub)
{
    L.cat = cat;
    g_free(L.sub);
    L.sub = g_strdup(sub);
    launcher_render_later();
}

static void launcher_set_all(gboolean all)
{
    L.all = all;
    if (all)
        gtk_widget_add_css_class(L.all_btn, "st-active");
    else
        gtk_widget_remove_css_class(L.all_btn, "st-active");
    launcher_render_later();
}

static void launcher_back(void)
{
    const char *text = gtk_editable_get_text(GTK_EDITABLE(L.search));
    if (text && *text)
        gtk_editable_set_text(GTK_EDITABLE(L.search), "");
    else if (L.all)
        launcher_set_all(FALSE);
    else if (L.sub)
        launcher_go(L.cat, NULL);
    else if (L.cat >= 0)
        launcher_go(-1, NULL);
    else
        launcher_hide();
}

static void launcher_launch(GAppInfo *info)
{
    launch(info, NULL);
    launcher_hide();
}

static void on_tile_activated(GtkFlowBox *box, GtkFlowBoxChild *child, gpointer data)
{
    (void)box; (void)data;
    GtkWidget *t = gtk_flow_box_child_get_child(child);
    switch (GPOINTER_TO_INT(g_object_get_data(G_OBJECT(t), "kind"))) {
    case TILE_APP:
        launcher_launch(g_object_get_data(G_OBJECT(t), "app"));
        break;
    case TILE_CAT:
        launcher_go(GPOINTER_TO_INT(g_object_get_data(G_OBJECT(t), "cat")), NULL);
        break;
    case TILE_SUB:
        launcher_go(L.cat, g_object_get_data(G_OBJECT(t), "sub"));
        break;
    }
}

static void on_side1_activated(GtkListBox *box, GtkListBoxRow *row, gpointer data)
{
    (void)box; (void)data;
    if (!L.syncing)
        launcher_go(GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "cat")), NULL);
}

static void on_side2_activated(GtkListBox *box, GtkListBoxRow *row, gpointer data)
{
    (void)box; (void)data;
    if (!L.syncing)
        launcher_go(L.cat, g_object_get_data(G_OBJECT(row), "sub"));
}

static void act_tile_pin(GSimpleAction *a, GVariant *p, gpointer info)
{
    (void)a; (void)p;
    char *id = strip_desktop(g_app_info_get_id(info));
    gboolean pinned = pins_contains(id);
    g_free(id);
    pins_set(info, !pinned);
}

/* Right-click on an app tile or row: pin or unpin it */
static void app_menu(GtkWidget *t, GAppInfo *info)
{
    char *id = strip_desktop(g_app_info_get_id(info));
    GMenu *menu = g_menu_new();
    g_menu_append(menu, pins_contains(id) ? "Unpin from bar" : "Pin to bar", "tile.pin");
    g_free(id);
    GSimpleActionGroup *group = g_simple_action_group_new();
    GSimpleAction *a = g_simple_action_new("pin", NULL);
    g_signal_connect_data(a, "activate", G_CALLBACK(act_tile_pin), g_object_ref(info),
                          (GClosureNotify)(void (*)(void))g_object_unref, 0);
    g_action_map_add_action(G_ACTION_MAP(group), G_ACTION(a));
    g_object_unref(a);
    popup_menu(t, G_MENU_MODEL(menu), "tile", G_ACTION_GROUP(group));
    g_object_unref(group);
    g_object_unref(menu);
}

static void on_flow_pressed(GtkGestureClick *g, int n, double x, double y, gpointer data)
{
    (void)n; (void)data;
    GtkFlowBoxChild *child = gtk_flow_box_get_child_at_pos(GTK_FLOW_BOX(L.flow), x, y);
    if (!child)
        return;
    GtkWidget *t = gtk_flow_box_child_get_child(child);
    GAppInfo *info = g_object_get_data(G_OBJECT(t), "app");
    if (!info)
        return;
    gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED);
    app_menu(t, info);
}

static void on_all_pressed(GtkGestureClick *g, int n, double x, double y, gpointer data)
{
    (void)n; (void)data;
    GtkFlowBoxChild *child = gtk_flow_box_get_child_at_pos(GTK_FLOW_BOX(L.all_list), x, y);
    if (!child)
        return;
    gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED);
    GtkWidget *box = gtk_flow_box_child_get_child(child);
    app_menu(box, g_object_get_data(G_OBJECT(box), "app"));
}

static void on_all_activated(GtkFlowBox *flow, GtkFlowBoxChild *child, gpointer data)
{
    (void)flow; (void)data;
    launcher_launch(g_object_get_data(G_OBJECT(gtk_flow_box_child_get_child(child)), "app"));
}

static void on_all_clicked(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    launcher_set_all(!L.all);
    all_btn_hint();
    launcher_focus_search();
}

/* The search field's placeholder: what the all-apps toggle does while the
 * pointer is on it, otherwise what a search searches */
static void all_btn_hint(void)
{
    if (L.on_all_btn) {
        gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(L.search),
            L.all ? "Show categories" : "Show all apps");
        return;
    }
    if (L.all || L.cat < 0) {
        gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(L.search), "Search apps");
        return;
    }
    /* in a category, searching stays in it: say which */
    char *sub = L.sub ? sub_label(L.sub) : NULL;
    char *hint = g_strdup_printf("Search %s", sub ? sub : main_cats[L.cat].label);
    gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(L.search), hint);
    g_free(hint);
    g_free(sub);
}

static void on_all_btn_enter(GtkEventControllerMotion *c, double x, double y, gpointer data)
{
    (void)c; (void)x; (void)y; (void)data;
    L.on_all_btn = TRUE;
    all_btn_hint();
}

static void on_all_btn_leave(GtkEventControllerMotion *c, gpointer data)
{
    (void)c; (void)data;
    L.on_all_btn = FALSE;
    all_btn_hint();
}

static void on_search_changed(GtkSearchEntry *e, gpointer data)
{
    (void)e; (void)data;
    launcher_render_later();
}

/* Enter launches the first match */
static void on_search_activate(GtkSearchEntry *e, gpointer data)
{
    (void)e; (void)data;
    if (L.render_id) {
        g_source_remove(L.render_id);
        launcher_render(NULL);
    }
    const char *text = gtk_editable_get_text(GTK_EDITABLE(L.search));
    if (!text || !*text)
        return;
    if (L.all) {
        GtkFlowBoxChild *child = gtk_flow_box_get_child_at_index(GTK_FLOW_BOX(L.all_list), 0);
        if (child)
            launcher_launch(g_object_get_data(G_OBJECT(gtk_flow_box_child_get_child(child)), "app"));
        return;
    }
    GtkFlowBoxChild *first = gtk_flow_box_get_child_at_index(GTK_FLOW_BOX(L.flow), 0);
    if (first)
        launcher_launch(g_object_get_data(G_OBJECT(gtk_flow_box_child_get_child(first)), "app"));
}

static gboolean on_launcher_key(GtkEventControllerKey *k, guint keyval, guint code,
                                GdkModifierType mods, gpointer data)
{
    (void)k; (void)code; (void)mods; (void)data;
    if (keyval == GDK_KEY_Escape) {
        launcher_back();
        return TRUE;
    }
    return FALSE;
}

/* A press on the transparent surface around the floating panel closes it */
static void on_outside_click(GtkGestureClick *g, int n, double x, double y, gpointer panel)
{
    (void)n;
    GtkWidget *root = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g));
    GtkWidget *hit = gtk_widget_pick(root, x, y, GTK_PICK_DEFAULT);
    if (!hit || (hit != panel && !gtk_widget_is_ancestor(hit, panel)))
        launcher_hide();
}

static void on_back_button(GtkGestureClick *g, int n, double x, double y, gpointer data)
{
    (void)g; (void)n; (void)x; (void)y; (void)data;
    launcher_back();
}

static GdkMonitor *first_monitor(void)
{
    GListModel *mons = gdk_display_get_monitors(gdk_display_get_default());
    GdkMonitor *m = g_list_model_get_n_items(mons) ? g_list_model_get_item(mons, 0) : NULL;
    if (m)
        g_object_unref(m);  /* the list keeps it */
    return m;
}

/*
 * The floating panels are transparent windows over the whole screen with
 * their card inside. Before the compositor's configure GTK would size one
 * to its card (or to the pixel it shrinks to when closed); starting at the
 * monitor's size keeps that first frame from showing a small card.
 */
static void overlay_on_monitor(GtkWindow *win)
{
    GdkMonitor *m = first_monitor();
    if (gtk_layer_get_monitor(win) != m)
        gtk_layer_set_monitor(win, m);
    if (m) {
        GdkRectangle r;
        gdk_monitor_get_geometry(m, &r);
        gtk_window_set_default_size(win, r.width, r.height);
    }
}

static GtkWidget *side_new(GtkWidget **list, GCallback activated, gboolean mid)
{
    *list = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(*list), GTK_SELECTION_SINGLE);
    gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(*list), TRUE);
    g_signal_connect(*list, "row-activated", activated, NULL);
    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER,
                                   GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), *list);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll), TRUE);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll), MAX_CONTENT_HEIGHT);
    gtk_widget_set_size_request(scroll, SIDE_WIDTH, -1);
    gtk_widget_add_css_class(scroll, "st-side");
    if (mid)
        gtk_widget_add_css_class(scroll, "st-side-mid");
    gtk_widget_set_visible(scroll, FALSE);
    return scroll;
}

static void launcher_build(void)
{
    L.win = GTK_WINDOW(gtk_window_new());
    gtk_application_add_window(S.app, L.win);
    gtk_window_set_title(L.win, "StackTask launcher");
    gtk_widget_add_css_class(GTK_WIDGET(L.win), "st-launcher");
    gtk_layer_init_for_window(L.win);
    gtk_layer_set_namespace(L.win, "stacktask-launcher");
    gtk_layer_set_layer(L.win, GTK_LAYER_SHELL_LAYER_OVERLAY);
    gtk_layer_set_keyboard_mode(L.win, GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
    overlay_on_monitor(L.win);
    /* all edges, but outside the bar's exclusive zone: a click on the
     * transparent part around the panel closes it */
    gtk_layer_set_anchor(L.win, GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
    gtk_layer_set_anchor(L.win, GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
    gtk_layer_set_anchor(L.win, GTK_LAYER_SHELL_EDGE_TOP, TRUE);
    gtk_layer_set_anchor(L.win, GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);

    L.search = gtk_search_entry_new();
    gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(L.search), "Search apps");
    gtk_search_entry_set_search_delay(GTK_SEARCH_ENTRY(L.search), 60);
    gtk_widget_add_css_class(L.search, "st-search");
    g_signal_connect(L.search, "search-changed", G_CALLBACK(on_search_changed), NULL);
    g_signal_connect(L.search, "activate", G_CALLBACK(on_search_activate), NULL);

    L.flow = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(L.flow), GTK_SELECTION_NONE);
    gtk_flow_box_set_activate_on_single_click(GTK_FLOW_BOX(L.flow), TRUE);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(L.flow), TRUE);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(L.flow), 5);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(L.flow), 5);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(L.flow), 4);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(L.flow), 4);
    gtk_widget_set_valign(L.flow, GTK_ALIGN_START);
    gtk_widget_add_css_class(L.flow, "st-grid");
    g_signal_connect(L.flow, "child-activated", G_CALLBACK(on_tile_activated), NULL);
    GtkGesture *right = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(right), GDK_BUTTON_SECONDARY);
    g_signal_connect(right, "pressed", G_CALLBACK(on_flow_pressed), NULL);
    gtk_widget_add_controller(L.flow, GTK_EVENT_CONTROLLER(right));

    GtkWidget *grid_scroll = L.grid_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(grid_scroll), GTK_POLICY_NEVER,
                                   GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_width(GTK_SCROLLED_WINDOW(grid_scroll), TRUE);
    /* as tall as the tiles, up to a limit; then it scrolls */
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(grid_scroll), TRUE);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(grid_scroll), MAX_CONTENT_HEIGHT);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(grid_scroll), L.flow);
    /* five tiles wide, also when a search finds nothing */
    gtk_widget_set_size_request(grid_scroll, GRID_WIDTH, -1);

    /* all apps, a list of icons and names in two columns */
    L.all_list = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(L.all_list), GTK_SELECTION_NONE);
    gtk_flow_box_set_activate_on_single_click(GTK_FLOW_BOX(L.all_list), TRUE);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(L.all_list), TRUE);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(L.all_list), 2);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(L.all_list), 2);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(L.all_list), 4);
    gtk_widget_set_valign(L.all_list, GTK_ALIGN_START);
    g_signal_connect(L.all_list, "child-activated", G_CALLBACK(on_all_activated), NULL);
    GtkGesture *all_right = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(all_right), GDK_BUTTON_SECONDARY);
    g_signal_connect(all_right, "pressed", G_CALLBACK(on_all_pressed), NULL);
    gtk_widget_add_controller(L.all_list, GTK_EVENT_CONTROLLER(all_right));
    L.all_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(L.all_scroll), GTK_POLICY_NEVER,
                                   GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(L.all_scroll), TRUE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(L.all_scroll), L.all_list);
    gtk_widget_set_size_request(L.all_scroll, GRID_WIDTH, -1);
    gtk_widget_add_css_class(L.all_scroll, "st-all");
    gtk_widget_set_visible(L.all_scroll, FALSE);

    L.side1 = side_new(&L.list1, G_CALLBACK(on_side1_activated), FALSE);
    L.side2 = side_new(&L.list2, G_CALLBACK(on_side2_activated), TRUE);

    GtkWidget *inset = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(inset, "st-inset");
    gtk_widget_set_overflow(inset, GTK_OVERFLOW_HIDDEN);
    gtk_box_append(GTK_BOX(inset), L.side1);
    gtk_box_append(GTK_BOX(inset), L.side2);
    gtk_box_append(GTK_BOX(inset), grid_scroll);
    gtk_box_append(GTK_BOX(inset), L.all_scroll);

    /* the search field, and right of it the all-apps toggle */
    L.search_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_hexpand(L.search, TRUE);
    gtk_box_append(GTK_BOX(L.search_row), L.search);
    L.all_btn = icon_button("view-list-symbolic");
    GtkEventController *all_motion = gtk_event_controller_motion_new();
    g_signal_connect(all_motion, "enter", G_CALLBACK(on_all_btn_enter), NULL);
    g_signal_connect(all_motion, "leave", G_CALLBACK(on_all_btn_leave), NULL);
    gtk_widget_add_controller(L.all_btn, all_motion);
    g_signal_connect(L.all_btn, "clicked", G_CALLBACK(on_all_clicked), NULL);
    gtk_box_append(GTK_BOX(L.search_row), L.all_btn);

    /* lock, log out, restart and shut down, at the bottom right */
    L.bottom = session_icons();

    GtkWidget *panel = L.panel = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_add_css_class(panel, "st-panel");
    gtk_widget_set_halign(panel, GTK_ALIGN_START);
    gtk_widget_set_valign(panel, GTK_ALIGN_START);
    gtk_box_append(GTK_BOX(panel), L.search_row);
    gtk_box_append(GTK_BOX(panel), inset);
    gtk_box_append(GTK_BOX(panel), L.bottom);
    GtkGesture *back = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(back), 8);  /* mouse back */
    g_signal_connect(back, "pressed", G_CALLBACK(on_back_button), NULL);
    gtk_widget_add_controller(panel, GTK_EVENT_CONTROLLER(back));

    /* the panel floats in the top left of a transparent surface */
    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(root, TRUE);
    gtk_widget_set_vexpand(root, TRUE);
    gtk_box_append(GTK_BOX(root), panel);
    GtkGesture *close = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(close), 0);
    g_signal_connect(close, "pressed", G_CALLBACK(on_outside_click), panel);
    gtk_widget_add_controller(root, GTK_EVENT_CONTROLLER(close));
    gtk_window_set_child(L.win, root);

    GtkEventController *keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_launcher_key), NULL);
    gtk_widget_add_controller(GTK_WIDGET(L.win), keys);
}

static void launcher_show(void)
{
    menu_hide();
    session_hide();
    calendar_hide();
    if (!L.win)
        launcher_build();
    if (L.dirty)
        launcher_load();
    L.cat = -1;
    g_clear_pointer(&L.sub, g_free);
    L.all = FALSE;
    gtk_widget_remove_css_class(L.all_btn, "st-active");
    L.on_all_btn = FALSE;
    all_btn_hint();
    session_icons_reset(L.bottom);
    gtk_editable_set_text(GTK_EDITABLE(L.search), "");
    if (L.render_id) {
        g_source_remove(L.render_id);
        L.render_id = 0;
    }
    launcher_render(NULL);
    overlay_on_monitor(L.win);
    panel_present(L.win);
    launcher_focus_search();
}

static void launcher_toggle(void)
{
    if (panel_shown(L.win))
        launcher_hide();
    else
        launcher_show();
}

/* ------------------------------------------------------------------ */
/* The bar                                                            */

static void plus_draw(GtkDrawingArea *area, cairo_t *cr, int w, int h, gpointer data)
{
    (void)data;
    GdkRGBA color;
    gtk_widget_get_color(GTK_WIDGET(area), &color);
    gdk_cairo_set_source_rgba(cr, &color);
    cairo_set_line_width(cr, 1.5);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    const double cx = w / 2.0, cy = h / 2.0, r = PLUS_SIZE / 2.0 - 0.75;
    cairo_move_to(cr, cx - r, cy);
    cairo_line_to(cr, cx + r, cy);
    cairo_move_to(cr, cx, cy - r);
    cairo_line_to(cr, cx, cy + r);
    cairo_stroke(cr);
}

static void on_add_clicked(GtkButton *b, gpointer data)
{
    (void)b; (void)data;
    launcher_toggle();
}

static const char *css =
    "window.st-bar { background: var(--st-frame); }"
    ".st-bar scrolledwindow, .st-bar viewport { background: transparent; }"
    ".st-item { margin: 3px 6px; padding: 6px 0; border-radius: 6px; }"
    ".st-item:hover { background: var(--st-button-checked); }"
    ".st-item.st-active { background: var(--st-frame-hover); }"
    ".st-item.st-idle image { opacity: 0.55; }"
    ".st-item.st-idle:hover image { opacity: 0.85; }"
    ".st-badge { font-family: var(--st-font-ui); font-size: var(--st-size-mini); font-weight: bold; color: var(--st-accent-text);"
    "  background: var(--st-accent); border-radius: 6px; padding: 0 3px; min-width: 6px; }"
    ".st-sep { background: var(--st-separator); min-height: 1px; margin: 6px 11px; }"
    ".st-parked { margin-bottom: 4px; }"
    ".st-dropline { background: var(--st-text-strong); border-radius: 1px; }"
    ".st-bar .st-add { margin: 3px 6px; padding: 4px 0 6px; min-height: 0; min-width: 0;"
    "  border-radius: 6px; color: var(--st-text-dim); background: none; box-shadow: none; }"
    ".st-bar .st-add:hover { color: var(--st-text-strong); }"
    ".st-tray-item { margin: 2px 6px; padding: 5px 0; border-radius: 6px; }"
    ".st-tray-item:hover { background: var(--st-button-checked); }"
    ".st-bar .st-clock { font-family: var(--st-font-ui); font-size: var(--st-size-label); font-weight: bold; color: var(--st-text);"
    "  margin: 6px 4px 0; padding: 5px 0; min-height: 0; min-width: 0; border-radius: 6px;"
    "  background: none; box-shadow: none; }"
    ".st-bar .st-clock:hover { background: var(--st-button-checked); }"
    ".st-bar .st-more { margin: 2px 6px 8px; padding: 6px 0; min-height: 0; min-width: 0;"
    "  border-radius: 6px; color: var(--st-text-dim); background: none; box-shadow: none; border: none; }"
    ".st-bar .st-more:hover { color: var(--st-text-strong); }"
    /* the session card, where mako shows notifications */
    ".st-card { background: var(--st-frame); padding: 8px; border-radius: 10px;"
    "  box-shadow: 0 3px 9px var(--st-shadow), 0 0 0 1px var(--st-highlight); }"
    ".st-note { padding: 10px 12px; }"
    /* the pop-up card: red edged while it holds a critical one */
    ".st-card.st-critical { box-shadow: 0 3px 9px var(--st-shadow), 0 0 0 1px var(--st-danger); }"
    ".st-note.st-critical .st-note-summary { color: var(--st-danger-text); }"
    ".st-low .st-note-summary, .st-low .st-note-body { color: var(--st-text-dim); }"
    ".st-note-action { padding: 3px 10px; min-height: 0; border-radius: 5px;"
    "  font-family: var(--st-font-ui); font-size: var(--st-size-label); color: var(--st-text); background: var(--st-frame-hover); box-shadow: none; }"
    ".st-note-action:hover { background: var(--st-accent); color: var(--st-accent-text); }"
    ".st-note + .st-note { border-top: 1px solid var(--st-menu-border); }"
    ".st-note-summary { font-family: var(--st-font-ui); font-size: var(--st-size-body); font-weight: bold; color: var(--st-text); }"
    ".st-note-body { font-family: var(--st-font-ui); font-size: var(--st-size-body); color: var(--st-text-body); }"
    ".st-notes-empty { font-family: var(--st-font-ui); font-size: var(--st-size-body); color: var(--st-text-faint); padding: 18px 12px; }"
    ".st-note-age { font-family: var(--st-font-ui); font-size: var(--st-size-xsmall); color: var(--st-text-muted); }"
    ".st-card .st-action { padding: 5px 10px; min-height: 0; border-radius: 6px;"
    "  font-family: var(--st-font-ui); font-size: var(--st-size-body); color: var(--st-text); background: none; box-shadow: none; }"
    ".st-card .st-action:hover { background: var(--st-accent); color: var(--st-accent-text); }"
    ".st-card .st-action:disabled { color: var(--st-text-disabled); }"
    ".st-activity { font-size: var(--st-size-tiny); color: var(--st-warning); margin: 0 2px 0 0; }"
    ".st-card separator { background: var(--st-separator); margin: 4px 6px; min-height: 1px; }"
    ".st-menu { padding: 6px; min-width: 200px; }"
    ".st-card .st-menu-back { color: var(--st-text-dim); }"
    ".st-menu-end { color: var(--st-text-dim); }"
    ".st-menu-close { color: var(--st-text-dim); padding: 2px; border-radius: 4px; }"
    /* the row stays lit while the pointer is on its close icon */
    ".st-card .st-menu-row:hover .st-action { background: var(--st-accent); color: var(--st-accent-text); }"
    ".st-card .st-menu-row:hover .st-menu-close { color: var(--st-accent-text); }"
    ".st-card .st-menu-row .st-menu-close:hover { background: color-mix(in srgb, currentColor 22%, transparent); }"
    /* popovers: our frame colour */
    "popover.st-popover > contents { background: var(--st-frame); color: var(--st-text);"
    "  border-radius: 8px; padding: 6px; box-shadow: 0 2px 8px var(--st-shadow); }"
    "popover.st-popover modelbutton { border-radius: 5px; padding: 4px 10px; min-height: 0; }"
    "popover.st-popover modelbutton:hover, popover.st-popover modelbutton:selected"
    "  { background: var(--st-accent); color: var(--st-accent-text); }"
    "popover.st-popover separator { background: var(--st-separator); margin: 4px 6px; }"
    /* calendar in a black inset */
    ".st-cal-inset { background: var(--st-base); border-radius: 8px; padding: 8px; }"
    ".st-cal-inset calendar { background: transparent; color: var(--st-text); border: none; }"
    ".st-cal-inset calendar > header { background: none; border: none; }"
    ".st-cal-inset calendar > header > button { background: none; box-shadow: none;"
    "  color: var(--st-text-dim); min-height: 0; }"
    ".st-cal-inset calendar > header > button:hover { color: var(--st-text-strong); }"
    ".st-cal-inset calendar > grid > label.day-name { color: var(--st-text-muted); font-size: var(--st-size-xsmall); }"
    ".st-cal-inset calendar > grid > label.week-number { color: var(--st-text-disabled); }"
    ".st-cal-inset calendar > grid > label.day-number { padding: 4px 6px; border-radius: 5px; }"
    ".st-cal-inset calendar > grid > label.day-number:hover { background: var(--st-row-hover); }"
    ".st-cal-inset calendar > grid > label.day-number.other-month { color: var(--st-text-disabled); }"
    ".st-cal-inset calendar > grid > label.today { font-weight: bold; color: var(--st-text-strong); }"
    ".st-cal-inset calendar > grid > label.day-number:selected"
    "  { background: var(--st-accent); color: var(--st-accent-text); }"
    /* launcher */
    "window.st-launcher { background: transparent; }"
    /* floating: a gap to the bar and the top, rounded all round, a shadow */
    ".st-panel { background: var(--st-frame); padding: 8px; margin: 0 16px;"
    "  border-radius: 10px; box-shadow: 0 4px 16px var(--st-shadow),"
    "  0 0 0 1px var(--st-highlight); }"
    ".st-search { font-family: var(--st-font-ui); font-size: var(--st-size-body); color: var(--st-text-strong); background: var(--st-field);"
    "  padding: 3px 8px; border-radius: 5px; min-height: 0; box-shadow: none;"
    "  border: none; outline: none; caret-color: var(--st-text-strong); }"
    ".st-search selection { background: var(--st-selection); }"
    ".st-inset { background: var(--st-base); border-radius: 8px; }"
    ".st-side { background: var(--st-side-1); border-radius: 8px 0 0 8px; box-shadow: 8px 0 var(--st-side-1); }"
    ".st-side.st-side-mid { background: var(--st-side-2); box-shadow: 8px 0 var(--st-side-2); }"
    ".st-side list { background: transparent; padding: 4px 0; }"
    ".st-side row { padding: 4px 10px; margin: 0 4px; border-radius: 5px; color: var(--st-text-muted);"
    "  font-size: var(--st-size-body); min-height: 0; }"
    ".st-side row:hover { background: var(--st-row-hover); color: var(--st-text); }"
    ".st-side row:selected, .st-side row:selected:hover { background: var(--st-accent); color: var(--st-accent-text); }"
    ".st-grid { background: transparent; padding: 10px; }"
    ".st-grid flowboxchild { padding: 0; border-radius: 8px; outline: none; }"
    ".st-grid flowboxchild:hover { background: var(--st-list-hover); }"
    ".st-grid flowboxchild:focus-visible { background: var(--st-focus-bg); }"
    ".st-tile { padding: 10px 4px 8px; }"
    ".st-tile-label { color: var(--st-text-body); font-size: var(--st-size-label); }"
    /* frameless icons: the all-apps toggle and the session actions */
    ".st-icon-btn { padding: 4px; min-height: 0; min-width: 0;"
    "  background: none; box-shadow: none; border: none; outline: none; }"
    ".st-icon-btn { color: var(--st-text-faint); }"
    ".st-icon-btn:hover { color: var(--st-text-dim); }"
    ".st-icon-btn.st-danger { color: var(--st-danger); }"
    ".st-icon-btn.st-danger:hover { color: var(--st-danger-hover); }"
    ".st-icon-btn.st-info, .st-icon-btn.st-info:hover { color: var(--st-info); }"
    ".st-icon-btn.st-active { color: var(--st-active); }"
    ".st-hint { font-family: var(--st-font-ui); font-size: var(--st-size-label); color: var(--st-text-dim); }"
    ".st-all flowbox { background: transparent; padding: 6px; }"
    ".st-all flowboxchild { padding: 4px 8px; border-radius: 6px; color: var(--st-text-body); font-size: var(--st-size-body);"
    "  min-height: 0; outline: none; }"
    ".st-all flowboxchild:hover { background: var(--st-list-hover); }"
    ".st-all flowboxchild:focus-visible { background: var(--st-focus-bg); }";

static void on_monitors_changed(GListModel *m, guint pos, guint removed, guint added, gpointer d)
{
    (void)m; (void)pos; (void)removed; (void)added; (void)d;
    gtk_layer_set_monitor(S.bar, first_monitor());
}

/* A click on the bar beside its icons and buttons closes what floats */
static void on_bar_pressed(GtkGestureClick *g, int n, double x, double y, gpointer data)
{
    (void)n; (void)data;
    static const char *own_click[] = { "st-item", "st-tray-item", "st-add", "st-clock",
                                       "st-more", NULL };
    GtkWidget *bar = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g));
    for (GtkWidget *w = gtk_widget_pick(bar, x, y, GTK_PICK_DEFAULT); w && w != bar;
         w = gtk_widget_get_parent(w))
        for (int i = 0; own_click[i]; i++)
            if (gtk_widget_has_css_class(w, own_click[i]))
                return;
    hide_floating();
}

/*
 * Where a drop at y puts the dragged entry e: its group and position
 * (counted without e), and the y of the line that shows it. Down to the +
 * among the pins and the running apps, before the first icon whose middle
 * is below the pointer; right between the two groups it stays in its own.
 * Below the + it is parked.
 */
static void drop_spot(Entry *e, double y, Group *g, int *idx, double *line_y)
{
    graphene_rect_t r, add;
    gboolean have_add = gtk_widget_compute_bounds(S.add, S.area, &add);
    if (have_add && y > add.origin.y + add.size.height) {
        GPtrArray *list = group_entries(GROUP_PARKED, NULL);
        int k = 0;
        *g = GROUP_PARKED;
        *idx = -1;
        *line_y = -1;
        for (guint i = 0; i < list->len && *line_y < 0; i++) {
            Entry *x = g_ptr_array_index(list, i);
            if (!gtk_widget_compute_bounds(x->row, S.area, &r))
                continue;
            if (y < r.origin.y + r.size.height / 2) {
                *idx = k;
                *line_y = r.origin.y - 3;
            } else {
                *line_y = -1;
            }
            k += x != e;
        }
        if (*line_y < 0) {
            Entry *last = list->len ? g_ptr_array_index(list, list->len - 1) : NULL;
            if (last && gtk_widget_compute_bounds(last->row, S.area, &r))
                *line_y = r.origin.y + r.size.height + 1;
            else if (gtk_widget_compute_bounds(S.tray_box, S.area, &r))
                *line_y = r.origin.y - 4;
            else
                *line_y = y;
        }
        g_ptr_array_free(list, TRUE);
        return;
    }

    GPtrArray *pins = group_entries(GROUP_PINNED, NULL), *tasks = group_entries(GROUP_TASKS, NULL);
    guint others = tasks->len - (g_ptr_array_find(tasks, e, NULL) ? 1 : 0);
    gboolean found = FALSE;
    for (int pass = 0; pass < 2 && !found; pass++) {
        GPtrArray *list = pass ? tasks : pins;
        int k = 0;
        for (guint i = 0; i < list->len && !found; i++) {
            Entry *x = g_ptr_array_index(list, i);
            if (!gtk_widget_compute_bounds(x->row, S.area, &r))
                continue;
            if (y < r.origin.y + r.size.height / 2) {
                found = TRUE;
                *line_y = r.origin.y - 3;
                if (pass == 0) {
                    *g = GROUP_PINNED;
                    *idx = k;
                } else if (k == 0 && pins->len && e->pinned) {
                    *g = GROUP_PINNED;      /* between the groups: stays a pin */
                    *idx = -1;
                } else {
                    *g = GROUP_TASKS;
                    *idx = k;
                }
            }
            k += x != e;
        }
    }
    if (!found) {
        Entry *last = tasks->len ? g_ptr_array_index(tasks, tasks->len - 1)
                    : pins->len ? g_ptr_array_index(pins, pins->len - 1) : NULL;
        if (last && gtk_widget_compute_bounds(last->row, S.area, &r))
            *line_y = r.origin.y + r.size.height + 1;
        else
            *line_y = have_add ? add.origin.y - 1 : y;
        *g = !others && e->pinned ? GROUP_PINNED : GROUP_TASKS;
        *idx = -1;
    }
    if (*g == GROUP_PINNED && !e->info) {   /* only apps with a desktop file are pinned */
        *g = GROUP_TASKS;
        *idx = 0;
    }
    g_ptr_array_free(pins, TRUE);
    g_ptr_array_free(tasks, TRUE);
}

/* the entry a drag of one of our icons carries, else NULL */
static Entry *drop_entry(GtkDropTarget *t)
{
    GdkDrop *drop = gtk_drop_target_get_current_drop(t);
    if (!drop || !gdk_drop_get_drag(drop))
        return NULL;   /* from another app */
    GdkContentProvider *content = gdk_drag_get_content(gdk_drop_get_drag(drop));
    GValue v = G_VALUE_INIT;
    g_value_init(&v, G_TYPE_STRING);
    Entry *e = NULL;
    if (content && gdk_content_provider_get_value(content, &v, NULL) && g_value_get_string(&v))
        e = g_hash_table_lookup(S.entries, g_value_get_string(&v));
    g_value_unset(&v);
    return e;
}

static GdkDragAction on_drop_motion(GtkDropTarget *t, double x, double y, gpointer data)
{
    (void)x; (void)data;
    Entry *e = drop_entry(t);
    if (!e) {
        gtk_widget_set_visible(S.drop_line, FALSE);
        return 0;
    }
    Group g;
    int idx;
    double line_y;
    drop_spot(e, y, &g, &idx, &line_y);
    gtk_widget_set_margin_top(S.drop_line, MAX(0, (int)line_y));
    gtk_widget_set_visible(S.drop_line, TRUE);
    return GDK_ACTION_MOVE;
}

static void on_drop_leave(GtkDropTarget *t, gpointer data)
{
    (void)t; (void)data;
    gtk_widget_set_visible(S.drop_line, FALSE);
}

static gboolean on_drop(GtkDropTarget *t, const GValue *value, double x, double y, gpointer data)
{
    (void)t; (void)x; (void)data;
    gtk_widget_set_visible(S.drop_line, FALSE);
    const char *key = G_VALUE_HOLDS_STRING(value) ? g_value_get_string(value) : NULL;
    Entry *e = key ? g_hash_table_lookup(S.entries, key) : NULL;
    if (!e)
        return FALSE;
    Group g;
    int idx;
    double line_y;
    drop_spot(e, y, &g, &idx, &line_y);
    entry_place(e, g, idx);
    return TRUE;
}

static void build_bar(void)
{
    GtkCssProvider *provider = gtk_css_provider_new();
    gtk_css_provider_load_from_string(provider, css);
    gtk_style_context_add_provider_for_display(gdk_display_get_default(),
        GTK_STYLE_PROVIDER(provider), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(provider);

    S.bar = GTK_WINDOW(gtk_window_new());
    gtk_application_add_window(S.app, S.bar);
    gtk_window_set_title(S.bar, "StackTask");
    gtk_widget_add_css_class(GTK_WIDGET(S.bar), "st-bar");
    gtk_layer_init_for_window(S.bar);
    gtk_layer_set_namespace(S.bar, "stacktask");
    gtk_layer_set_layer(S.bar, GTK_LAYER_SHELL_LAYER_TOP);
    gtk_layer_set_keyboard_mode(S.bar, GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
    gtk_layer_set_anchor(S.bar, GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
    gtk_layer_set_anchor(S.bar, GTK_LAYER_SHELL_EDGE_TOP, TRUE);
    gtk_layer_set_anchor(S.bar, GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);
    gtk_layer_auto_exclusive_zone_enable(S.bar);
    gtk_layer_set_monitor(S.bar, first_monitor());
    g_signal_connect(gdk_display_get_monitors(gdk_display_get_default()), "items-changed",
                     G_CALLBACK(on_monitors_changed), NULL);
    gtk_widget_set_size_request(GTK_WIDGET(S.bar), BAR_WIDTH, -1);

    S.pinned_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    S.tasks_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    S.separator = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(S.separator, "st-sep");
    gtk_widget_set_visible(S.separator, FALSE);

    GtkWidget *add = S.add = gtk_button_new();
    GtkWidget *plus = gtk_drawing_area_new();
    gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(plus), PLUS_SIZE);
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(plus), PLUS_SIZE);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(plus), plus_draw, NULL, NULL);
    gtk_widget_set_halign(plus, GTK_ALIGN_CENTER);
    gtk_button_set_child(GTK_BUTTON(add), plus);
    gtk_widget_add_css_class(add, "flat");
    gtk_widget_add_css_class(add, "st-add");
    gtk_widget_set_focusable(add, FALSE);
    g_signal_connect(add, "clicked", G_CALLBACK(on_add_clicked), NULL);
    add_right_click(add);

    GtkWidget *column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_margin_top(column, 6);
    gtk_box_append(GTK_BOX(column), S.pinned_box);
    gtk_box_append(GTK_BOX(column), S.separator);
    gtk_box_append(GTK_BOX(column), S.tasks_box);
    gtk_box_append(GTK_BOX(column), add);

    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER,
                                   GTK_POLICY_EXTERNAL);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), column);
    gtk_widget_set_vexpand(scroll, TRUE);

    S.tray_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    S.parked_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(S.parked_box, "st-parked");

    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_append(GTK_BOX(bar), scroll);
    gtk_box_append(GTK_BOX(bar), S.parked_box);
    gtk_box_append(GTK_BOX(bar), S.tray_box);
    gtk_box_append(GTK_BOX(bar), clock_new());

    /* the line a dragged icon shows where it would go, over the icons */
    S.drop_line = gtk_drawing_area_new();
    gtk_widget_add_css_class(S.drop_line, "st-dropline");
    gtk_widget_set_size_request(S.drop_line, -1, 2);
    gtk_widget_set_valign(S.drop_line, GTK_ALIGN_START);
    gtk_widget_set_margin_start(S.drop_line, 9);
    gtk_widget_set_margin_end(S.drop_line, 9);
    gtk_widget_set_can_target(S.drop_line, FALSE);
    gtk_widget_set_visible(S.drop_line, FALSE);
    S.area = gtk_overlay_new();
    gtk_overlay_set_child(GTK_OVERLAY(S.area), bar);
    gtk_overlay_add_overlay(GTK_OVERLAY(S.area), S.drop_line);
    GtkDropTarget *drop = gtk_drop_target_new(G_TYPE_STRING, GDK_ACTION_MOVE);
    g_signal_connect(drop, "enter", G_CALLBACK(on_drop_motion), NULL);
    g_signal_connect(drop, "motion", G_CALLBACK(on_drop_motion), NULL);
    g_signal_connect(drop, "leave", G_CALLBACK(on_drop_leave), NULL);
    g_signal_connect(drop, "drop", G_CALLBACK(on_drop), NULL);
    gtk_widget_add_controller(S.area, GTK_EVENT_CONTROLLER(drop));
    gtk_window_set_child(S.bar, S.area);
    GtkGesture *press = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(press), 0);
    g_signal_connect(press, "pressed", G_CALLBACK(on_bar_pressed), NULL);
    gtk_widget_add_controller(bar, GTK_EVENT_CONTROLLER(press));
    gtk_box_append(GTK_BOX(bar), session_button_new());

    gtk_window_present(S.bar);
}

/* ------------------------------------------------------------------ */
/* Application                                                        */

/*
 * Map every panel, closed, right after start: a new surface learns the
 * monitor's scale from labwc only once it is on screen (each surface for
 * itself), and better then than at its first opening.
 */
static void panel_prepare(GtkWindow *win)
{
    overlay_on_monitor(win);
    panel_hide(win);
    gtk_window_present(win);
    panel_set_input(win, FALSE);
}

static gboolean panels_prepare(gpointer data)
{
    (void)data;
    if (!M.win)
        menu_build();
    if (!P.win)
        session_build();
    if (!K.win)
        calendar_build();
    if (!L.win)
        launcher_build();
    panel_prepare(M.win);
    panel_prepare(P.win);
    panel_prepare(K.win);
    panel_prepare(L.win);
    return G_SOURCE_REMOVE;
}

/* prepare the panels once the bar has its scale, so it is not kept waiting */
static void on_bar_scale(GdkSurface *bar, GParamSpec *pspec, gpointer data)
{
    (void)pspec; (void)data;
    if (!scale_is_right(bar))
        return;
    g_signal_handlers_disconnect_by_func(bar, on_bar_scale, NULL);
    g_idle_add(panels_prepare, NULL);
}

static void on_activate(GtkApplication *app, gpointer data)
{
    (void)data;
    /* Started again (from a key binding, say): toggle the launcher */
    if (S.started) {
        launcher_toggle();
        return;
    }
    S.started = TRUE;
    S.app = app;
    S.bus = g_application_get_dbus_connection(G_APPLICATION(app));

    GdkDisplay *display = gdk_display_get_default();
    if (!GDK_IS_WAYLAND_DISPLAY(display) || !gtk_layer_is_supported()) {
        g_printerr("stacktask needs a Wayland compositor with layer-shell, such as labwc\n");
        g_application_quit(G_APPLICATION(app));
        return;
    }
    /* the colours: the Stack theme library sets light or dark from the theme
     * when it's installed; without it, the built-in Stack Dark is dark */
    if (!stack_ui_theme_init(NULL, NULL))
        g_object_set(gtk_settings_get_default(), "gtk-application-prefer-dark-theme", TRUE, NULL);

    S.entries = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, entry_free);
    S.resolve_cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    S.pins = g_ptr_array_new_with_free_func(g_free);
    S.warned = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    S.pins_path = pins_path();

    build_bar();
    pins_load(TRUE);
    GFile *f = g_file_new_for_path(S.pins_path);
    S.pins_monitor = g_file_monitor_file(f, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
    g_object_unref(f);
    if (S.pins_monitor)
        g_signal_connect(S.pins_monitor, "changed", G_CALLBACK(on_pins_changed), NULL);
    S.app_monitor = g_app_info_monitor_get();
    g_signal_connect(S.app_monitor, "changed", G_CALLBACK(on_apps_changed), NULL);

    toplevels_init();
    if (S.bus)
        tray_init();
    notify_init();
    schedule_refresh();
    GdkSurface *bar = gtk_native_get_surface(GTK_NATIVE(S.bar));
    if (bar && !scale_is_right(bar))
        g_signal_connect(bar, "notify::scale", G_CALLBACK(on_bar_scale), NULL);
    else
        g_idle_add(panels_prepare, NULL);
}

/* App actions, over D-Bus too: gdbus call --session --dest nl.davekok.StackTask
 * --object-path /nl/davekok/StackTask --method org.gtk.Actions.Activate session [] {} */
static void act_app_launcher(GSimpleAction *a, GVariant *p, gpointer d)
{
    (void)a; (void)p; (void)d;
    launcher_toggle();
}

static void act_app_session(GSimpleAction *a, GVariant *p, gpointer d)
{
    (void)a; (void)p; (void)d;
    session_toggle();
}

#ifdef STACKTASK_TEST
/* test builds: open the menu of the first app icon, or of tray item n */
static void act_test_menu(GSimpleAction *a, GVariant *p, gpointer d)
{
    (void)a; (void)d;
    const char *what = g_variant_get_string(p, NULL);
    if (g_str_has_prefix(what, "tray")) {
        GHashTableIter it;
        TrayItem *t;
        g_hash_table_iter_init(&it, T.items);
        while (g_hash_table_iter_next(&it, NULL, (gpointer *)&t))
            if (strstr(t->id, what + 5) && t->menu_path) {
                tray_show_menu(t);
                return;
            }
    } else {
        GtkWidget *row = gtk_widget_get_first_child(S.pinned_box);
        GHashTableIter it;
        Entry *e;
        g_hash_table_iter_init(&it, S.entries);
        while (g_hash_table_iter_next(&it, NULL, (gpointer *)&e))
            if (e->row == row)
                entry_menu(e);
    }
}
#endif

static void act_app_calendar(GSimpleAction *a, GVariant *p, gpointer d)
{
    (void)a; (void)p; (void)d;
    calendar_toggle();
}

static void act_app_dnd(GSimpleAction *a, GVariant *p, gpointer d)
{
    (void)a; (void)p; (void)d;
    P.dnd = !P.dnd;
    if (P.dnd_check)
        gtk_widget_set_opacity(P.dnd_check, P.dnd ? 1.0 : 0.0);
}

int main(int argc, char **argv)
{
    GtkApplication *app = gtk_application_new(APP_ID, G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), NULL);
    const GActionEntry actions[] = {
        { .name = "launcher", .activate = act_app_launcher },
        { .name = "session",  .activate = act_app_session },
        { .name = "calendar", .activate = act_app_calendar },
        { .name = "do-not-disturb", .activate = act_app_dnd },
#ifdef STACKTASK_TEST
        { .name = "test-menu", .activate = act_test_menu, .parameter_type = "s" },
#endif
    };
    g_action_map_add_action_entries(G_ACTION_MAP(app), actions, G_N_ELEMENTS(actions), NULL);
    int status = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);
    return status;
}
