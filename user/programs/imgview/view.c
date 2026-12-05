/*
 * view.c - zoom and pan: where the picture is on the screen.
 *
 * The picture as decoded (already upright, as its camera data said) is
 * image_w x image_h. The user can turn it further (struct turn: mirror,
 * then quarter turns clockwise); the "shown" picture is the result, with
 * width and height swapped after one or three quarter turns.
 *
 * The view keeps three numbers about the shown picture: `scale` (screen
 * pixels per picture pixel), and (cx, cy), the picture point at the
 * middle of the area. Everything else follows:
 *
 *     screen x = area_w / 2 + (picture x - cx) * scale
 *
 * Zooming around a point keeps the picture point under it fixed: work
 * out that point before, change the scale, put it back under the same
 * screen point. Panning moves (cx, cy). After every change the centre is
 * clamped so the picture can't be pushed out of sight: along an axis
 * where the picture is smaller than the area it stays centred; where it
 * is bigger, its edges stop at the area's edges.
 *
 * view_affine turns this into the six numbers the renderer needs to go
 * from a screen pixel straight to a pixel of the decoded picture,
 * undoing the turn on the way.
 */
#include "photos.h"

void view_shown_size(const struct view *v, double *w, double *h)
{
    bool swap = v->turn.quarter & 1;
    *w = swap ? v->image_h : v->image_w;
    *h = swap ? v->image_w : v->image_h;
}

double view_fit_scale(const struct view *v)
{
    double w, h;
    view_shown_size(v, &w, &h);
    if (w < 1 || h < 1 || v->area_w < 1 || v->area_h < 1)
        return 1.0;
    double sx = v->area_w / w, sy = v->area_h / h;
    double s = sx < sy ? sx : sy;
    return s > 1.0 ? 1.0 : s;
}

/* The smallest zoom: the fit, or a little less, but at least a few
 * pixels on screen. */
double view_min_scale(const struct view *v)
{
    double w, h;
    view_shown_size(v, &w, &h);
    double fit = view_fit_scale(v);
    double tiny = 8.0 / (w > h ? w : h);
    double s = fit * 0.5;
    return s > tiny ? s : (tiny < fit ? tiny : fit);
}

static double clamp_scale(const struct view *v, double s)
{
    double lo = view_min_scale(v);
    if (s < lo)
        s = lo;
    if (s > VIEW_SCALE_MAX)
        s = VIEW_SCALE_MAX;
    return s;
}

static void clamp_axis(double *c, double size, double scale, double area)
{
    double half = area / 2.0 / scale;          /* half the area, in picture pixels */
    if (size * scale <= area)
        *c = size / 2.0;
    else if (*c < half)
        *c = half;
    else if (*c > size - half)
        *c = size - half;
}

static void clamp_center(struct view *v)
{
    double w, h;
    view_shown_size(v, &w, &h);
    clamp_axis(&v->cx, w, v->scale, v->area_w);
    clamp_axis(&v->cy, h, v->scale, v->area_h);
}

void view_fit(struct view *v)
{
    double w, h;
    view_shown_size(v, &w, &h);
    v->scale = view_fit_scale(v);
    v->cx = w / 2.0;
    v->cy = h / 2.0;
    v->fitted = true;
}

void view_init(struct view *v, int32_t image_w, int32_t image_h, int32_t area_w,
               int32_t area_h)
{
    memset(v, 0, sizeof *v);
    v->image_w = image_w > 0 ? image_w : 1;
    v->image_h = image_h > 0 ? image_h : 1;
    v->area_w = area_w > 0 ? area_w : 1;
    v->area_h = area_h > 0 ? area_h : 1;
    view_fit(v);
}

void view_zoom_at(struct view *v, double scale, double px, double py)
{
    scale = clamp_scale(v, scale);
    /* The picture point under (px, py) now... */
    double ix = v->cx + (px - v->area_w / 2.0) / v->scale;
    double iy = v->cy + (py - v->area_h / 2.0) / v->scale;
    v->scale = scale;
    /* ...is still there afterwards. */
    v->cx = ix - (px - v->area_w / 2.0) / scale;
    v->cy = iy - (py - v->area_h / 2.0) / scale;
    v->fitted = false;
    clamp_center(v);
    /* Zooming back to exactly the fit is "fitted" again. */
    double fit = view_fit_scale(v);
    if (scale > fit * 0.999 && scale < fit * 1.001) {
        double w, h;
        view_shown_size(v, &w, &h);
        v->scale = fit;
        v->fitted = true;
        clamp_center(v);
    }
}

void view_pan(struct view *v, double dx, double dy)
{
    v->cx -= dx / v->scale;
    v->cy -= dy / v->scale;
    clamp_center(v);
}

void view_resize(struct view *v, int32_t area_w, int32_t area_h)
{
    v->area_w = area_w > 0 ? area_w : 1;
    v->area_h = area_h > 0 ? area_h : 1;
    if (v->fitted)
        view_fit(v);
    else {
        v->scale = clamp_scale(v, v->scale);
        clamp_center(v);
    }
}

struct turn turn_then(struct turn a, struct turn b)
{
    /* b's mirror comes after a's quarter turns: mirroring after turning
     * by q is the same as turning by -q after mirroring. */
    struct turn r;
    if (b.mirror) {
        r.mirror = !a.mirror;
        r.quarter = (uint8_t)((4 - a.quarter + b.quarter) & 3);
    } else {
        r.mirror = a.mirror;
        r.quarter = (uint8_t)((a.quarter + b.quarter) & 3);
    }
    return r;
}

bool turn_is_none(struct turn t)
{
    return t.quarter == 0 && !t.mirror;
}

int turn_orientation(struct turn t)
{
    /* EXIF orientation n says how to turn the STORED picture to show it:
     * 1 none, 6 = 90 clockwise, 3 = 180, 8 = 270; 2 mirror, then 5, 4, 7
     * for mirror + 90, 180, 270 (see gfx_image_orient). */
    static const int plain[4] = { 1, 6, 3, 8 };
    static const int mirrored[4] = { 2, 7, 4, 5 };
    return t.mirror ? mirrored[t.quarter & 3] : plain[t.quarter & 3];
}

void view_turn(struct view *v, int quarters, bool mirror)
{
    /* Keep the same part of the picture in the middle: turn the centre
     * point with the picture. */
    double w, h;
    view_shown_size(v, &w, &h);
    double cx = v->cx, cy = v->cy;
    struct turn step = { (uint8_t)(quarters & 3), mirror };
    if (mirror)
        cx = w - cx;
    for (int q = 0; q < (quarters & 3); q++) {
        double nx = h - cy, ny = cx;      /* clockwise: (x, y) -> (h - y, x) */
        cx = nx;
        cy = ny;
        double t = w;
        w = h;
        h = t;
    }
    v->turn = turn_then(v->turn, step);
    v->cx = cx;
    v->cy = cy;
    if (v->fitted)
        view_fit(v);
    else {
        v->scale = clamp_scale(v, v->scale);
        clamp_center(v);
    }
}

bool view_all_visible(const struct view *v)
{
    double w, h;
    view_shown_size(v, &w, &h);
    return w * v->scale <= v->area_w + 0.5 && h * v->scale <= v->area_h + 0.5;
}

void view_picture_box(const struct view *v, double *x, double *y, double *w, double *h)
{
    double sw, sh;
    view_shown_size(v, &sw, &sh);
    *w = sw * v->scale;
    *h = sh * v->scale;
    *x = v->area_w / 2.0 - v->cx * v->scale;
    *y = v->area_h / 2.0 - v->cy * v->scale;
    if (v->scale == 1.0) {
        /* At 100 % keep picture pixels on screen pixels (sharp, never
         * half a pixel off). */
        *x = (double)(int64_t)(*x < 0 ? *x - 0.5 : *x + 0.5);
        *y = (double)(int64_t)(*y < 0 ? *y - 0.5 : *y + 0.5);
    }
}

/*
 * Shown point (u, v) -> decoded picture point (x, y). The shown picture
 * is the decoded one mirrored (if so), then turned `quarter` times
 * clockwise. One clockwise turn takes a W x H picture's point (x, y) to
 * (H - y, x); undoing it takes shown (u, v) back to (v, H' - u) where H'
 * = the shown height... worked out for each case below.
 */
void view_affine(const struct view *v, struct affine *out)
{
    /* Area pixel (sx, sy) -> shown point: u = (sx - ox) / s, likewise v. */
    double x0, y0, bw, bh;
    view_picture_box(v, &x0, &y0, &bw, &bh);
    double inv = 1.0 / v->scale;
    double W = v->image_w, H = v->image_h;
    /* u = inv * sx - inv * x0, v = inv * sy - inv * y0 */
    double ua = inv, uc = -inv * x0, vb = inv, vc = -inv * y0;
    /* (x, y) of the mirrored picture as functions of u and v. */
    double a = 0, b = 0, c = 0, d = 0, e = 0, f = 0;
    switch (v->turn.quarter & 3) {
    case 0:                             /* x = u, y = v */
        a = ua; c = uc; e = vb; f = vc;
        break;
    case 1:                             /* x = v, y = H - u */
        b = vb; c = vc; d = -ua; f = H - uc;
        break;
    case 2:                             /* x = W - u, y = H - v */
        a = -ua; c = W - uc; e = -vb; f = H - vc;
        break;
    default:                            /* x = W - v, y = u */
        b = -vb; c = W - vc; d = ua; f = uc;
        break;
    }
    if (v->turn.mirror) {               /* undo the mirror: x -> W - x */
        a = -a;
        b = -b;
        c = W - c;
    }
    out->a = a; out->b = b; out->c = c;
    out->d = d; out->e = e; out->f = f;
}

void view_to_picture(const struct view *v, double x, double y, double *px, double *py)
{
    struct affine m;
    view_affine(v, &m);
    *px = m.a * x + m.b * y + m.c;
    *py = m.d * x + m.e * y + m.f;
}

/* A natural logarithm and exponential good enough for a slider (the
 * library has none): ln via the series of atanh, exp via squaring. */
static double ln(double x)
{
    if (x <= 0)
        return -1e9;
    int k = 0;
    while (x > 2.0) { x /= 2.0; k++; }
    while (x < 1.0) { x *= 2.0; k--; }
    double t = (x - 1) / (x + 1), t2 = t * t, sum = 0, term = t;
    for (int n = 1; n < 40; n += 2) {
        sum += term / n;
        term *= t2;
    }
    return 2 * sum + k * 0.69314718055994531;
}

static double expo(double x)
{
    int k = 0;
    while (x > 0.5) { x /= 2; k++; }
    while (x < -0.5) { x /= 2; k++; }
    double sum = 1, term = 1;
    for (int n = 1; n < 20; n++) {
        term *= x / n;
        sum += term;
    }
    while (k-- > 0)
        sum *= sum;
    return sum;
}

uint32_t view_scale_to_permille(const struct view *v, double scale)
{
    double lo = ln(view_min_scale(v)), hi = ln(VIEW_SCALE_MAX);
    if (hi - lo < 1e-9)
        return 0;
    double t = (ln(scale) - lo) / (hi - lo);
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    return (uint32_t)(t * 1000 + 0.5);
}

double view_permille_to_scale(const struct view *v, uint32_t permille)
{
    double lo = ln(view_min_scale(v)), hi = ln(VIEW_SCALE_MAX);
    if (permille > 1000)
        permille = 1000;
    return expo(lo + (hi - lo) * permille / 1000.0);
}

double view_step_scale(const struct view *v, int direction)
{
    /* Steps of 1/4 more or less, landing exactly on 100 % and on the
     * fit when passing them. */
    double s = v->scale, next = direction > 0 ? s * 1.25 : s / 1.25;
    double fit = view_fit_scale(v);
    double marks[2] = { fit, 1.0 };
    for (int i = 0; i < 2; i++) {
        double m = marks[i];
        if (direction > 0 && s < m * 0.999 && next > m * 1.001)
            next = m;
        if (direction < 0 && s > m * 1.001 && next < m * 0.999)
            next = m;
    }
    return clamp_scale(v, next);
}
