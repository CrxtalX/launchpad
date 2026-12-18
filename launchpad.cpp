// Launchpad - a macOS-style application launcher for Linux (X11 / XFCE / xfwm4)
// Build: see Makefile (needs gtk3 development files)
//
// Usage:
//   launchpad                       open the launchpad (run again to close it = toggle)
//   launchpad --wallpaper FILE      use FILE as blurred background instead of grabbing the screen
//
// Keys: type to search | Enter launch first/selected result | Esc clear search / close
//       Left/Right/PageUp/PageDown change page (or move selection while searching)
// Mouse: click an app to launch, click empty space to close, drag / scroll to change page

#include <gtk/gtk.h>
#include <gio/gdesktopappinfo.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <string>
#include <vector>

namespace {

constexpr int COLS = 7;
constexpr int ROWS = 5;
constexpr int PER_PAGE = COLS * ROWS;

struct AppItem {
    GAppInfo   *info;
    std::string name;      // display name
    std::string folded;    // casefolded name
    std::string haystack;  // casefolded name + generic name + keywords + id
};

struct State {
    GtkApplication *app = nullptr;
    GtkWidget *win = nullptr;
    GtkWidget *area = nullptr;
    GdkPixbuf *blurred = nullptr;
    std::string wallpaper;

    int W = 0, H = 0;

    std::vector<AppItem> apps;
    std::vector<int> shown;                    // indices into apps
    std::map<int, cairo_surface_t *> icons;    // cache by apps index

    std::string query;
    int sel = 0;

    int page = 0;
    double offset = 0;                         // animated page position

    bool pressed = false, dragging = false;
    double pressX = 0, pressY = 0, dragStart = 0;
    int pressIdx = -1;

    double appear = 0;
    gint64 lastFrame = 0;

    double scrollAccum = 0;
    gint64 lastScroll = 0, lastFlip = 0;
};

State S;

// ---------------------------------------------------------------- helpers

std::string fold(const char *s) {
    if (!s) return "";
    char *f = g_utf8_casefold(s, -1);
    std::string r = f;
    g_free(f);
    return r;
}

int page_count() {
    return std::max(1, (int)((S.shown.size() + PER_PAGE - 1) / PER_PAGE));
}

struct Geo { double cellW, cellH, gridL, gridT, icon; };

Geo geo() {
    Geo g;
    g.cellW = S.W * 0.125;
    g.cellH = S.H * 0.16;
    g.gridL = (S.W - COLS * g.cellW) / 2.0;
    g.gridT = S.H * 0.075;
    g.icon = std::min(g.cellW * 0.46, g.cellH * 0.58);
    return g;
}

void search_rect(double &x, double &y, double &w, double &h) {
    w = std::max(S.W * 0.17, 260.0);
    h = std::max(S.H * 0.030, 30.0);
    x = (S.W - w) / 2.0;
    y = S.H * 0.032;
}

double dots_y() { return S.H * 0.90; }
double dot_r() { return std::max(3.0, S.H * 0.0045); }
double dot_spacing() { return dot_r() * 4.4; }

void rounded(cairo_t *cr, double x, double y, double w, double h, double r) {
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
    cairo_close_path(cr);
}

PangoLayout *make_layout(cairo_t *cr, const std::string &txt, double px, bool bold,
                         double maxw, PangoAlignment al) {
    PangoLayout *l = pango_cairo_create_layout(cr);
    PangoFontDescription *fd = pango_font_description_new();
    pango_font_description_set_family(fd, "Sans");
    pango_font_description_set_weight(fd, bold ? PANGO_WEIGHT_MEDIUM : PANGO_WEIGHT_NORMAL);
    pango_font_description_set_absolute_size(fd, px * PANGO_SCALE);
    pango_layout_set_font_description(l, fd);
    pango_font_description_free(fd);
    pango_layout_set_text(l, txt.c_str(), -1);
    if (maxw > 0) {
        pango_layout_set_width(l, (int)(maxw * PANGO_SCALE));
        pango_layout_set_height(l, -1);
        pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END);
    }
    pango_layout_set_alignment(l, al);
    return l;
}

// ------------------------------------------------------- background / blur

void blur_axis(GdkPixbuf *pb, bool horiz, int r) {
    int w = gdk_pixbuf_get_width(pb), h = gdk_pixbuf_get_height(pb);
    int stride = gdk_pixbuf_get_rowstride(pb), nch = gdk_pixbuf_get_n_channels(pb);
    guchar *d = gdk_pixbuf_get_pixels(pb);
    int lines = horiz ? h : w, len = horiz ? w : h;
    int lstep = horiz ? stride : nch, estep = horiz ? nch : stride;
    std::vector<int> buf(len);
    for (int l = 0; l < lines; l++) {
        guchar *base = d + (size_t)l * lstep;
        for (int c = 0; c < 3; c++) {
            for (int i = 0; i < len; i++) buf[i] = base[(size_t)i * estep + c];
            long sum = 0;
            for (int k = -r; k <= r; k++) sum += buf[std::clamp(k, 0, len - 1)];
            for (int i = 0; i < len; i++) {
                base[(size_t)i * estep + c] = (guchar)(sum / (2 * r + 1));
                sum += buf[std::min(i + r + 1, len - 1)] - buf[std::max(i - r, 0)];
            }
        }
    }
}

GdkPixbuf *cover_scale(GdkPixbuf *src, int W, int H) {
    int w = gdk_pixbuf_get_width(src), h = gdk_pixbuf_get_height(src);
    double f = std::max((double)W / w, (double)H / h);
    int nw = std::max(W, (int)std::ceil(w * f)), nh = std::max(H, (int)std::ceil(h * f));
    GdkPixbuf *scaled = gdk_pixbuf_scale_simple(src, nw, nh, GDK_INTERP_BILINEAR);
    GdkPixbuf *crop = gdk_pixbuf_new_subpixbuf(scaled, (nw - W) / 2, (nh - H) / 2, W, H);
    GdkPixbuf *copy = gdk_pixbuf_copy(crop);
    g_object_unref(crop);
    g_object_unref(scaled);
    return copy;
}

GdkPixbuf *make_background(const GdkRectangle &r) {
    GdkPixbuf *src = nullptr;

    if (!S.wallpaper.empty()) {
        GdkPixbuf *wp = gdk_pixbuf_new_from_file(S.wallpaper.c_str(), nullptr);
        if (wp) {
            src = cover_scale(wp, r.width, r.height);
            g_object_unref(wp);
        }
    }
    if (!src)
        src = gdk_pixbuf_get_from_window(gdk_get_default_root_window(), r.x, r.y, r.width, r.height);
    if (!src) {
        src = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, 16, 9);
        gdk_pixbuf_fill(src, 0x2a2f3aff);
    }

    int sw = std::max(8, r.width / 6), sh = std::max(8, r.height / 6);
    GdkPixbuf *small = gdk_pixbuf_scale_simple(src, sw, sh, GDK_INTERP_HYPER);
    g_object_unref(src);
    for (int i = 0; i < 3; i++) {
        blur_axis(small, true, 6);
        blur_axis(small, false, 6);
    }
    return small;
}

// ------------------------------------------------------------------- apps

void load_apps() {
    GList *all = g_app_info_get_all();
    std::map<std::string, bool> seen;
    for (GList *i = all; i; i = i->next) {
        GAppInfo *a = G_APP_INFO(i->data);
        if (!g_app_info_should_show(a)) continue;
        const char *n = g_app_info_get_display_name(a);
        if (!n || !*n) continue;
        const char *id = g_app_info_get_id(a);
        std::string key = id ? id : n;
        if (seen[key]) continue;
        seen[key] = true;

        AppItem it;
        it.info = G_APP_INFO(g_object_ref(a));
        it.name = n;
        it.folded = fold(n);
        it.haystack = it.folded;
        if (G_IS_DESKTOP_APP_INFO(a)) {
            GDesktopAppInfo *d = G_DESKTOP_APP_INFO(a);
            it.haystack += " " + fold(g_desktop_app_info_get_generic_name(d));
            const char *const *kw = g_desktop_app_info_get_keywords(d);
            for (; kw && *kw; kw++) it.haystack += " " + fold(*kw);
        }
        if (id) it.haystack += " " + fold(id);
        S.apps.push_back(std::move(it));
    }
    g_list_free_full(all, g_object_unref);
    std::sort(S.apps.begin(), S.apps.end(),
              [](const AppItem &a, const AppItem &b) { return a.folded < b.folded; });
}

void refilter() {
    S.shown.clear();
    std::string q = fold(S.query.c_str());
    std::vector<int> prefix, rest;
    for (int i = 0; i < (int)S.apps.size(); i++) {
        if (q.empty()) { S.shown.push_back(i); continue; }
        if (S.apps[i].folded.rfind(q, 0) == 0) prefix.push_back(i);
        else if (S.apps[i].haystack.find(q) != std::string::npos) rest.push_back(i);
    }
    if (!q.empty()) {
        S.shown = prefix;
        S.shown.insert(S.shown.end(), rest.begin(), rest.end());
    }
    S.sel = 0;
    S.page = 0;
}

cairo_surface_t *get_icon(int appIdx, int size) {
    auto it = S.icons.find(appIdx);
    if (it != S.icons.end()) return it->second;

    int scale = gtk_widget_get_scale_factor(S.area);
    GtkIconTheme *theme = gtk_icon_theme_get_default();
    GtkIconInfo *ii = nullptr;
    GIcon *gi = g_app_info_get_icon(S.apps[appIdx].info);
    if (gi)
        ii = gtk_icon_theme_lookup_by_gicon_for_scale(theme, gi, size, scale, GTK_ICON_LOOKUP_FORCE_SIZE);
    if (!ii)
        ii = gtk_icon_theme_lookup_icon_for_scale(theme, "application-x-executable", size, scale,
                                                  GTK_ICON_LOOKUP_FORCE_SIZE);
    if (!ii)
        ii = gtk_icon_theme_lookup_icon_for_scale(theme, "image-missing", size, scale,
                                                  GTK_ICON_LOOKUP_FORCE_SIZE);
    cairo_surface_t *surf = nullptr;
    if (ii) {
        GdkPixbuf *pb = gtk_icon_info_load_icon(ii, nullptr);
        if (pb) {
            surf = gdk_cairo_surface_create_from_pixbuf(pb, scale, gtk_widget_get_window(S.win));
            g_object_unref(pb);
        }
        g_object_unref(ii);
    }
    S.icons[appIdx] = surf;
    return surf;
}

// ------------------------------------------------------------- actions

void close_window() {
    if (S.win) gtk_widget_destroy(S.win);
}

void launch(int appIdx) {
    GdkAppLaunchContext *ctx = gdk_display_get_app_launch_context(gdk_display_get_default());
    GError *err = nullptr;
    if (!g_app_info_launch(S.apps[appIdx].info, nullptr, G_APP_LAUNCH_CONTEXT(ctx), &err)) {
        g_warning("Could not launch %s: %s", S.apps[appIdx].name.c_str(), err ? err->message : "?");
        if (err) g_error_free(err);
    }
    g_object_unref(ctx);
    close_window();
}

void change_page(int d) {
    S.page = std::clamp(S.page + d, 0, page_count() - 1);
    gtk_widget_queue_draw(S.area);
}

int hit_item(double x, double y) {
    Geo g = geo();
    double ox = (S.page - S.offset) * S.W;
    double lx = x - ox - g.gridL, ly = y - g.gridT;
    if (lx < 0 || ly < 0) return -1;
    int col = (int)(lx / g.cellW), row = (int)(ly / g.cellH);
    if (col >= COLS || row >= ROWS) return -1;
    double fx = lx - col * g.cellW, fy = ly - row * g.cellH;
    if (fx < g.cellW * 0.1 || fx > g.cellW * 0.9 || fy > g.cellH * 0.95) return -1;
    int idx = S.page * PER_PAGE + row * COLS + col;
    return idx < (int)S.shown.size() ? idx : -1;
}

int hit_dot(double x, double y) {
    int n = page_count();
    double sp = dot_spacing();
    double startX = S.W / 2.0 - (n - 1) * sp / 2.0;
    if (std::fabs(y - dots_y()) > sp) return -1;
    for (int i = 0; i < n; i++)
        if (std::fabs(x - (startX + i * sp)) <= sp / 2.0) return i;
    return -1;
}

// --------------------------------------------------------------- drawing

void draw_search(cairo_t *cr) {
    double x, y, w, h;
    search_rect(x, y, w, h);

    rounded(cr, x + 0.5, y + 0.5, w - 1, h - 1, h * 0.22);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.16);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.30);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);

    bool empty = S.query.empty();
    PangoLayout *l = make_layout(cr, empty ? "Search" : S.query, h * 0.46, false, w - h * 1.4,
                                 PANGO_ALIGN_LEFT);
    int tw, th;
    pango_layout_get_pixel_size(l, &tw, &th);

    double iconW = h * 0.42, gap = h * 0.25;
    double startX = empty ? x + (w - (iconW + gap + tw)) / 2.0 : x + h * 0.4;

    // magnifier
    double r = iconW * 0.34;
    double cx = startX + r + 1, cy = y + h / 2.0 - r * 0.15;
    cairo_set_source_rgba(cr, 1, 1, 1, 0.7);
    cairo_set_line_width(cr, std::max(1.4, h * 0.05));
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_arc(cr, cx, cy, r, 0, 2 * M_PI);
    cairo_stroke(cr);
    cairo_move_to(cr, cx + r * 0.71, cy + r * 0.71);
    cairo_line_to(cr, cx + r * 1.4, cy + r * 1.4);
    cairo_stroke(cr);

    // text
    double tx = startX + iconW + gap, ty = y + (h - th) / 2.0;
    cairo_set_source_rgba(cr, 1, 1, 1, empty ? 0.65 : 1.0);
    cairo_move_to(cr, tx, ty);
    pango_cairo_show_layout(cr, l);
    if (!empty) {
        cairo_set_line_width(cr, 1);
        cairo_move_to(cr, tx + tw + 2, ty + 1);
        cairo_line_to(cr, tx + tw + 2, ty + th - 1);
        cairo_stroke(cr);
    }
    g_object_unref(l);
}

void draw_label(cairo_t *cr, const std::string &name, double x, double y, double w, double px) {
    PangoLayout *l = make_layout(cr, name, px, false, w, PANGO_ALIGN_CENTER);
    cairo_set_source_rgba(cr, 0, 0, 0, 0.55);
    cairo_move_to(cr, x, y + 1);
    pango_cairo_show_layout(cr, l);
    cairo_set_source_rgba(cr, 1, 1, 1, 1);
    cairo_move_to(cr, x, y);
    pango_cairo_show_layout(cr, l);
    g_object_unref(l);
}

void draw_content(cairo_t *cr) {
    Geo g = geo();
    int pages = page_count();
    double labelPx = std::max(11.0, S.H * 0.0135);

    int p0 = (int)std::floor(S.offset), p1 = (int)std::ceil(S.offset);
    for (int p = p0; p <= p1; p++) {
        if (p < 0 || p >= pages) continue;
        double ox = (p - S.offset) * S.W;
        if (ox > S.W || ox + S.W < 0) continue;
        for (int k = 0; k < PER_PAGE; k++) {
            int idx = p * PER_PAGE + k;
            if (idx >= (int)S.shown.size()) break;
            int col = k % COLS, row = k / COLS;
            double cx = ox + g.gridL + col * g.cellW, cy = g.gridT + row * g.cellH;

            if (!S.query.empty() && idx == S.sel) {
                rounded(cr, cx + g.cellW * 0.06, cy, g.cellW * 0.88, g.cellH * 0.92, g.cellW * 0.06);
                cairo_set_source_rgba(cr, 1, 1, 1, 0.16);
                cairo_fill(cr);
            }

            int ai = S.shown[idx];
            double ix = cx + (g.cellW - g.icon) / 2.0, iy = cy + g.cellH * 0.12;
            cairo_surface_t *surf = get_icon(ai, (int)g.icon);
            if (surf) {
                cairo_set_source_surface(cr, surf, ix, iy);
                bool dim = S.pressed && !S.dragging && S.pressIdx == idx;
                cairo_paint_with_alpha(cr, dim ? 0.6 : 1.0);
            }
            draw_label(cr, S.apps[ai].name, cx + g.cellW * 0.06, iy + g.icon + g.cellH * 0.06,
                       g.cellW * 0.88, labelPx);
        }
    }

    // page dots
    double sp = dot_spacing(), r = dot_r();
    double startX = S.W / 2.0 - (pages - 1) * sp / 2.0;
    int cur = (int)std::lround(S.offset);
    for (int i = 0; i < pages; i++) {
        cairo_arc(cr, startX + i * sp, dots_y(), r, 0, 2 * M_PI);
        cairo_set_source_rgba(cr, 1, 1, 1, i == cur ? 0.9 : 0.35);
        cairo_fill(cr);
    }

    draw_search(cr);
}

gboolean on_draw(GtkWidget *, cairo_t *cr, gpointer) {
    // blurred background
    if (S.blurred) {
        int bw = gdk_pixbuf_get_width(S.blurred), bh = gdk_pixbuf_get_height(S.blurred);
        cairo_save(cr);
        cairo_scale(cr, (double)S.W / bw, (double)S.H / bh);
        gdk_cairo_set_source_pixbuf(cr, S.blurred, 0, 0);
        cairo_pattern_t *pat = cairo_get_source(cr);
        cairo_pattern_set_filter(pat, CAIRO_FILTER_BILINEAR);
        cairo_pattern_set_extend(pat, CAIRO_EXTEND_PAD);
        cairo_paint(cr);
        cairo_restore(cr);
    }
    cairo_set_source_rgba(cr, 0, 0, 0, 0.22);
    cairo_paint(cr);

    // content with "zoom + fade in" animation
    double t = std::clamp(S.appear, 0.0, 1.0);
    double e = 1.0 - std::pow(1.0 - t, 3.0);
    double sc = 1.08 - 0.08 * e;
    cairo_save(cr);
    cairo_translate(cr, S.W / 2.0, S.H / 2.0);
    cairo_scale(cr, sc, sc);
    cairo_translate(cr, -S.W / 2.0, -S.H / 2.0);
    cairo_push_group(cr);
    draw_content(cr);
    cairo_pop_group_to_source(cr);
    cairo_paint_with_alpha(cr, e);
    cairo_restore(cr);
    return TRUE;
}

gboolean on_tick(GtkWidget *w, GdkFrameClock *fc, gpointer) {
    gint64 now = gdk_frame_clock_get_frame_time(fc);
    double dt = S.lastFrame ? (now - S.lastFrame) / 1e6 : 0.016;
    S.lastFrame = now;
    dt = std::min(dt, 0.05);

    bool dirty = false;
    if (S.appear < 1.0) {
        S.appear = std::min(1.0, S.appear + dt / 0.22);
        dirty = true;
    }
    if (!S.dragging) {
        double d = S.page - S.offset;
        if (std::fabs(d) > 0.0005) {
            S.offset += d * (1.0 - std::exp(-dt * 14.0));
            dirty = true;
        } else if (S.offset != S.page) {
            S.offset = S.page;
            dirty = true;
        }
    }
    if (dirty) gtk_widget_queue_draw(w);
    return G_SOURCE_CONTINUE;
}

// ---------------------------------------------------------------- input

gboolean on_button_press(GtkWidget *, GdkEventButton *ev, gpointer) {
    if (ev->button != 1) return TRUE;
    S.pressed = true;
    S.dragging = false;
    S.pressX = ev->x;
    S.pressY = ev->y;
    S.dragStart = S.offset;
    S.pressIdx = hit_item(ev->x, ev->y);
    gtk_widget_queue_draw(S.area);
    return TRUE;
}

gboolean on_motion(GtkWidget *, GdkEventMotion *ev, gpointer) {
    if (!S.pressed) return TRUE;
    double dx = ev->x - S.pressX;
    if (!S.dragging && std::fabs(dx) > 10 && page_count() > 1) S.dragging = true;
    if (S.dragging) {
        S.offset = std::clamp(S.dragStart - dx / S.W, -0.3, page_count() - 1 + 0.3);
        gtk_widget_queue_draw(S.area);
    }
    return TRUE;
}

gboolean on_button_release(GtkWidget *, GdkEventButton *ev, gpointer) {
    if (ev->button != 1 || !S.pressed) return TRUE;
    S.pressed = false;

    if (S.dragging) {
        S.dragging = false;
        double dx = ev->x - S.pressX;
        int np = S.page;
        if (dx < -S.W * 0.08) np++;
        else if (dx > S.W * 0.08) np--;
        S.page = std::clamp(np, 0, page_count() - 1);
        gtk_widget_queue_draw(S.area);
        return TRUE;
    }

    double sx, sy, sw, sh;
    search_rect(sx, sy, sw, sh);
    if (ev->x >= sx && ev->x <= sx + sw && ev->y >= sy && ev->y <= sy + sh) {
        gtk_widget_queue_draw(S.area);
        return TRUE;
    }
    int dot = hit_dot(ev->x, ev->y);
    if (dot >= 0) {
        S.page = dot;
        gtk_widget_queue_draw(S.area);
        return TRUE;
    }
    int idx = hit_item(ev->x, ev->y);
    if (idx >= 0) {
        if (idx == S.pressIdx) launch(S.shown[idx]);
        else gtk_widget_queue_draw(S.area);
    } else {
        close_window();
    }
    return TRUE;
}

gboolean on_scroll(GtkWidget *, GdkEventScroll *ev, gpointer) {
    gint64 now = g_get_monotonic_time();
    double delta = 0;
    switch (ev->direction) {
        case GDK_SCROLL_UP:
        case GDK_SCROLL_LEFT:   delta = -1.0; break;
        case GDK_SCROLL_DOWN:
        case GDK_SCROLL_RIGHT:  delta = 1.0; break;
        case GDK_SCROLL_SMOOTH: delta = ev->delta_x + ev->delta_y; break;
        default: break;
    }
    if (now - S.lastScroll > 250000) S.scrollAccum = 0;
    S.lastScroll = now;
    S.scrollAccum += delta;
    if (std::fabs(S.scrollAccum) >= 1.0 && now - S.lastFlip > 300000) {
        change_page(S.scrollAccum > 0 ? 1 : -1);
        S.scrollAccum = 0;
        S.lastFlip = now;
    }
    return TRUE;
}

void select_move(int d) {
    if (S.shown.empty()) return;
    S.sel = std::clamp(S.sel + d, 0, (int)S.shown.size() - 1);
    S.page = S.sel / PER_PAGE;
    gtk_widget_queue_draw(S.area);
}

gboolean on_key(GtkWidget *, GdkEventKey *ev, gpointer) {
    guint k = ev->keyval;
    bool searching = !S.query.empty();

    switch (k) {
        case GDK_KEY_Escape:
            if (searching) { S.query.clear(); refilter(); gtk_widget_queue_draw(S.area); }
            else close_window();
            return TRUE;
        case GDK_KEY_Return:
        case GDK_KEY_KP_Enter:
            if (searching && !S.shown.empty()) launch(S.shown[S.sel]);
            return TRUE;
        case GDK_KEY_Right: searching ? select_move(1) : change_page(1); return TRUE;
        case GDK_KEY_Left:  searching ? select_move(-1) : change_page(-1); return TRUE;
        case GDK_KEY_Down:  if (searching) select_move(COLS); return TRUE;
        case GDK_KEY_Up:    if (searching) select_move(-COLS); return TRUE;
        case GDK_KEY_Page_Down: change_page(1); return TRUE;
        case GDK_KEY_Page_Up:   change_page(-1); return TRUE;
        case GDK_KEY_Home: S.page = 0; gtk_widget_queue_draw(S.area); return TRUE;
        case GDK_KEY_End:  S.page = page_count() - 1; gtk_widget_queue_draw(S.area); return TRUE;
        case GDK_KEY_BackSpace:
            if (searching) {
                const char *s = S.query.c_str();
                const char *prev = g_utf8_find_prev_char(s, s + S.query.size());
                S.query.erase(prev ? (size_t)(prev - s) : 0);
                refilter();
                gtk_widget_queue_draw(S.area);
            }
            return TRUE;
        default: break;
    }

    if (!(ev->state & (GDK_CONTROL_MASK | GDK_MOD1_MASK))) {
        gunichar c = gdk_keyval_to_unicode(k);
        if (c >= 32 && g_unichar_isprint(c)) {
            char buf[8] = {0};
            g_unichar_to_utf8(c, buf);
            S.query += buf;
            refilter();
            gtk_widget_queue_draw(S.area);
            return TRUE;
        }
    }
    return FALSE;
}

void on_destroy(GtkWidget *, gpointer) {
    for (auto &kv : S.icons)
        if (kv.second) cairo_surface_destroy(kv.second);
    S.icons.clear();
    for (auto &a : S.apps) g_object_unref(a.info);
    S.apps.clear();
    if (S.blurred) { g_object_unref(S.blurred); S.blurred = nullptr; }
    S.win = nullptr;
    S.area = nullptr;
}

// ----------------------------------------------------------- window setup

void build_window() {
    GtkApplication *app = S.app;
    std::string wp = S.wallpaper;
    S = State();
    S.app = app;
    S.wallpaper = wp;

    GdkDisplay *d = gdk_display_get_default();
    GdkSeat *seat = gdk_display_get_default_seat(d);
    int px = 0, py = 0;
    gdk_device_get_position(gdk_seat_get_pointer(seat), nullptr, &px, &py);
    GdkMonitor *mon = gdk_display_get_monitor_at_point(d, px, py);
    if (!mon) mon = gdk_display_get_primary_monitor(d);
    GdkRectangle r;
    gdk_monitor_get_geometry(mon, &r);
    int monIdx = 0;
    for (int i = 0; i < gdk_display_get_n_monitors(d); i++)
        if (gdk_display_get_monitor(d, i) == mon) monIdx = i;

    S.W = r.width;
    S.H = r.height;

    // grab + blur BEFORE our window exists so we don't capture ourselves
    S.blurred = make_background(r);
    load_apps();
    refilter();

    S.win = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(S.win), "Launchpad");
    gtk_window_set_decorated(GTK_WINDOW(S.win), FALSE);
    gtk_window_set_skip_taskbar_hint(GTK_WINDOW(S.win), TRUE);
    gtk_window_set_skip_pager_hint(GTK_WINDOW(S.win), TRUE);
    gtk_window_set_keep_above(GTK_WINDOW(S.win), TRUE);
    gtk_window_set_default_size(GTK_WINDOW(S.win), r.width, r.height);
    gtk_window_move(GTK_WINDOW(S.win), r.x, r.y);
    gtk_window_fullscreen_on_monitor(GTK_WINDOW(S.win), gdk_display_get_default_screen(d), monIdx);

    S.area = gtk_drawing_area_new();
    gtk_widget_add_events(S.area, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK |
                                      GDK_POINTER_MOTION_MASK | GDK_SCROLL_MASK |
                                      GDK_SMOOTH_SCROLL_MASK);
    gtk_container_add(GTK_CONTAINER(S.win), S.area);

    g_signal_connect(S.area, "draw", G_CALLBACK(on_draw), nullptr);
    g_signal_connect(S.area, "button-press-event", G_CALLBACK(on_button_press), nullptr);
    g_signal_connect(S.area, "button-release-event", G_CALLBACK(on_button_release), nullptr);
    g_signal_connect(S.area, "motion-notify-event", G_CALLBACK(on_motion), nullptr);
    g_signal_connect(S.area, "scroll-event", G_CALLBACK(on_scroll), nullptr);
    g_signal_connect(S.win, "key-press-event", G_CALLBACK(on_key), nullptr);
    g_signal_connect(S.win, "destroy", G_CALLBACK(on_destroy), nullptr);
    gtk_widget_add_tick_callback(S.area, on_tick, nullptr, nullptr);

    gtk_widget_show_all(S.win);
    gtk_window_present(GTK_WINDOW(S.win));
}

void on_activate(GApplication *, gpointer) {
    // Running the launcher again while it is open closes it (toggle behaviour).
    if (S.win) close_window();
    else build_window();
}

}  // namespace

int main(int argc, char **argv) {
    std::string wallpaper;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--wallpaper" && i + 1 < argc) wallpaper = argv[++i];
        else if (a == "--help" || a == "-h") {
            g_print("Usage: launchpad [--wallpaper FILE]\n");
            return 0;
        }
    }

    GtkApplication *app = gtk_application_new("org.local.Launchpad", G_APPLICATION_DEFAULT_FLAGS);
    S.app = app;
    S.wallpaper = wallpaper;
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), nullptr);

    char *args[] = {argv[0], nullptr};
    int status = g_application_run(G_APPLICATION(app), 1, args);
    g_object_unref(app);
    return status;
}
