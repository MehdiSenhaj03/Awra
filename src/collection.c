/* Awra 2 collection view: a virtualized grid of tiles or list of rows with
 * columns (Awra 1's AwraGridView over GtkGridView and AwraDataView over
 * GtkColumnView), for collections of any size: only the items on screen
 * have widgets, built by the application's factory and recycled as the
 * view scrolls.
 *
 * Geometry is Awra 1's (awra.css .awra-grid child, awradataview with the
 * compact-table, canvas-table and spaced-rows roles): grid tiles take
 * GtkGridView's columns (as many as fit, at most max-columns, the width
 * shared evenly) with a 4 px margin and 8 px padding, radius 8, hover in
 * control-hover, selection in selection with a 1 px inner focus line; list
 * rows are radius 4 with selection and cap-hover, cells padded 5 x 10, and
 * column headers are transparent buttons (4 10 8 padding, 24 px min,
 * .86em of .86em, weight 500, muted) with GTK's sort indicator.
 *
 * Interaction is GTK's list grammar: click selects, Ctrl toggles, Shift
 * extends, double click / Return activates, arrows move the cursor; a press
 * in the blank (between tiles, beside a row's name) draws a rubberband that
 * scrolls the view at its edges; a drag from an item emits drag-begin for
 * the application's drag and drop.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later */

#include "awra-private.h"
#include "a11y.h"

#include <stdio.h>

#define CELL_PAD_X 10
#define CELL_PAD_Y 5
#define TILE_MARGIN 4
#define TILE_PAD 8
#define DRAG_THRESHOLD 8
#define EDGE_SCROLL 32
#define GROUP_H 40 /* a group's heading: its title over a line, logical */

typedef struct Column {
  char *title;
  int width; /* logical, -1: natural of the title */
  bool expand, visible, resizable;
  int x, w; /* computed, raster, relative to the view */
} Column;

typedef struct Bound {
  int index;
  AwraWidget **cells; /* one per column (grid: one) */
} Bound;

typedef struct CollExt {
  int layout;
  int n;
  AwraCollectionSetup setup;
  AwraCollectionBind bind;
  AwraCollectionUnbind unbind;
  void *data;
  AwraDestroyNotify destroy;
  Column *cols;
  int ncols;
  int *order; /* the columns as shown, left to right */
  bool reorderable;
  int sort_col;
  bool sort_desc;
  bool sort_hidden; /* no arrow (a GTK theme without a sort-indicator rule) */
  bool show_header;
  int item_w, item_h; /* grid content size, logical */
  int row_h;          /* list row height, logical */
  int row_gap;        /* list: blank below each row, logical (Awra 1's spaced-rows) */
  int max_cols;
  int inset;       /* a blank along both sides, logical: part of no item */
  int lead;        /* more of it on the leading side, logical */
  bool whole_rows; /* list: a row is an item over its whole width, not only its name */
  /* computed, raster */
  int header_h, grid_cols, tile_h, content_h, view_h;
  double col_w;
  double vvalue;
  /* bound items: a window over [first, first + nvis) */
  Bound *vis;
  int first, nvis;
  /* recycled cells, per column */
  AwraWidget ***pool;
  int *npool, *cappool;
  /* selection */
  uint8_t *sel;
  int sel_cap, sel_count;
  int cursor, anchor;
  int hover, drop;
  bool layout_dirty;
  /* pointer */
  int press_index, press_col;
  bool press_content, press_selected, press_header, press_scrollbar, press_dbl;
  int press_mods;
  int press_x, press_y; /* window, raster */
  double press_v;       /* vvalue at press */
  bool band, dnd;
  double band_x0, band_y0, band_x1, band_y1; /* content coordinates, raster */
  uint8_t *band_initial;
  /* its look (awra_collection_view_set_band_style): 0 Awra 1's rubberband */
  bool band_styled, band_accent, band_fade;
  float band_fill, band_border, band_radius;
  float band_strength; /* 1 while drawn, down to 0 as it lets go */
  unsigned edge_tick;
  int last_x, last_y;
  int resize_col, resize_w0;
  int header_hover;
  /* a header carried to another place: its left edge (raster, relative
   * to the view, left to right) and where the pointer holds it */
  bool moving;
  int move_x, move_grab;
  /* scroll indicator */
  /* the overlay indicator as GtkScrolledWindow's: its opacity bar_t
   * fading (1 s, ease-out cubic) from bar_from to bar_to since bar_start,
   * the last scroll, a check every 500 ms that hides it 2 s after */
  float bar_t, bar_from, bar_to;
  double bar_start, bar_scrolled;
  bool bar_over;
  unsigned fade_tick, conceal_timer;
  /* a wheel's notch: the tick that carries vvalue to glide_to */
  unsigned glide_tick;
  double glide_to;
  AwraTextLayout **titles;
  /* groups (awra_collection_view_set_groups): items [gstart[g], gstart[g + 1])
   * under the heading gtitle[g]; with none, one group without a heading */
  int ngroups;
  int *gstart;
  char **gtitle;
  int *gy;     /* computed: each group's top, content coordinates, raster */
  int group_h; /* computed: a heading's height, 0 without groups */
} CollExt;

#define CX(w) AWRA_EXT(w, CollExt)

static void coll_emit_selection(AwraWidget *w);

/* ----------------------------------------------------------------------- */
/* Geometry */

/* The blank along each side (raster). */
static int side_inset(const CollExt *x)
{
  return awra_px(x->inset);
}

/* The blank on the leading side: the same and what was added to it. */
static int lead_inset(const CollExt *x)
{
  return awra_px(x->inset + x->lead);
}

static int list_row_h(const CollExt *x)
{
  return awra_px(x->row_h > 0 ? x->row_h : 30);
}

static AwraFont header_font(void)
{
  /* awra.css sets font-size: .86em on both the header and its buttons:
   * the titles inherit both, .86 x .86 of the body */
  AwraFont f = awra_font_for(AWRA_TYPOGRAPHY_BODY);
  f.size *= 0.86f * 0.86f;
  f.weight = 500;
  return f;
}

static int compute_header_h(const CollExt *x)
{
  if (x->layout != AWRA_COLLECTION_LIST || !x->show_header || x->ncols == 0) {
    return 0;
  }
  AwraFont f = header_font();
  const int text = (int)ceilf(awra_font_line_height(&f));
  return BK_MAX(awra_px(24), BK_MAX(text, awra_px(16))) + awra_px(4) + awra_px(8);
}

static int title_width(CollExt *x, int c)
{
  AwraFont f = header_font();
  const char *t = x->cols[c].title ? x->cols[c].title : "";
  return (int)ceilf(awra_text_width(&f, t, (int)strlen(t))) + awra_px(2 * CELL_PAD_X) +
         (c == x->sort_col && !x->sort_hidden ? awra_px(16 + 6) : 0);
}

static void compute_columns(AwraWidget *w)
{
  CollExt *x = CX(w);
  int fixed = 0, nexp = 0;
  for (int c = 0; c < x->ncols; c++) {
    Column *col = &x->cols[c];
    if (!col->visible) {
      col->w = 0;
      continue;
    }
    if (col->expand) {
      nexp++;
      col->w = col->width > 0 ? awra_px(col->width) : title_width(x, c);
    }
    else {
      col->w = col->width > 0 ? awra_px(col->width) : title_width(x, c);
    }
    fixed += col->w;
  }
  int extra = w->w - lead_inset(x) - side_inset(x) - fixed;
  int cx = lead_inset(x);
  for (int k = 0; k < x->ncols; k++) {
    Column *col = &x->cols[x->order[k]];
    if (!col->visible) {
      col->x = cx;
      continue;
    }
    if (col->expand && extra > 0 && nexp > 0) {
      const int add = extra / nexp;
      col->w += add;
      extra -= add;
      nexp--;
    }
    col->x = cx;
    cx += col->w;
  }
}

/* Groups: with none set, one group of every item and no heading. */
static int group_count(const CollExt *x)
{
  return x->ngroups > 0 ? x->ngroups : 1;
}

static int group_start(const CollExt *x, int g)
{
  return x->ngroups > 0 ? x->gstart[g] : 0;
}

static int group_end(const CollExt *x, int g)
{
  return g + 1 < group_count(x) ? group_start(x, g + 1) : x->n;
}

static int group_top(const CollExt *x, int g)
{
  return x->ngroups > 0 ? x->gy[g] : 0;
}

static int per_row(const CollExt *x)
{
  return x->layout == AWRA_COLLECTION_GRID ? BK_MAX(1, x->grid_cols) : 1;
}

/* The group of an item: the last one starting at or before it. */
static int group_of(const CollExt *x, int i)
{
  int lo = 0, hi = group_count(x) - 1;
  while (lo < hi) {
    const int mid = (lo + hi + 1) / 2;
    if (group_start(x, mid) <= i) {
      lo = mid;
    }
    else {
      hi = mid - 1;
    }
  }
  return lo;
}

/* The group at a content height: the last one whose top is at or above it. */
static int group_at_y(const CollExt *x, double cy)
{
  int lo = 0, hi = group_count(x) - 1;
  while (lo < hi) {
    const int mid = (lo + hi + 1) / 2;
    if (group_top(x, mid) <= cy) {
      lo = mid;
    }
    else {
      hi = mid - 1;
    }
  }
  return lo;
}

/* The top of an item's row, content coordinates. */
static double item_top(const CollExt *x, int i)
{
  const int g = group_of(x, i);
  return group_top(x, g) + x->group_h + (double)((i - group_start(x, g)) / per_row(x)) * x->tile_h;
}

/* The first item of the row an item is on. */
static int row_first(const CollExt *x, int i)
{
  const int g = group_of(x, i), s = group_start(x, g);
  return s + (i - s) / per_row(x) * per_row(x);
}

/* The first item whose row ends below a content height (n: none). */
static int first_item_from(const CollExt *x, double cy)
{
  const int g = group_at_y(x, cy);
  const double ly = cy - group_top(x, g) - x->group_h;
  const int row = ly < 0 || x->tile_h <= 0 ? 0 : (int)(ly / x->tile_h);
  const int i = group_start(x, g) + row * per_row(x);
  return BK_MIN(i < group_end(x, g) ? i : group_end(x, g), x->n);
}

/* The last item whose row starts above a content height (-1: none). */
static int last_item_to(const CollExt *x, double cy)
{
  const int g = group_at_y(x, cy);
  const double ly = cy - group_top(x, g) - x->group_h;
  if (ly < 0 || x->tile_h <= 0) {
    return group_start(x, g) - 1;
  }
  const int row = (int)(ly / x->tile_h);
  return BK_MIN(group_end(x, g) - 1, group_start(x, g) + (row + 1) * per_row(x) - 1);
}

static void compute_geometry(AwraWidget *w)
{
  CollExt *x = CX(w);
  x->header_h = compute_header_h(x);
  x->view_h = BK_MAX(0, w->h - x->header_h);
  if (x->layout == AWRA_COLLECTION_GRID) {
    const int min_w = awra_px(x->item_w + 2 * (TILE_PAD + TILE_MARGIN));
    const int avail = BK_MAX(0, w->w - lead_inset(x) - side_inset(x));
    int cols = min_w > 0 ? avail / min_w : 1;
    cols = BK_CLAMP(cols, 1, x->max_cols > 0 ? x->max_cols : 7);
    x->grid_cols = cols;
    /* GtkGridView: (width + spacing) / n_columns - spacing in whole
     * application pixels (an int division), the rest left at the end */
    x->col_w = floor((double)avail / awra_scale() / cols) * awra_scale();
    x->tile_h = awra_px(x->item_h + 2 * (TILE_PAD + TILE_MARGIN));
  }
  else {
    compute_columns(w);
    x->grid_cols = 1;
    x->col_w = w->w;
    x->tile_h = list_row_h(x) + awra_px(x->row_gap);
  }
  /* each group: its heading, then its rows (in a grid, a group starts a row) */
  x->group_h = x->ngroups > 0 ? awra_px(GROUP_H) : 0;
  const int cols = per_row(x);
  /* starts kept in order and within the items, the first at 0 */
  for (int g = 0; g < x->ngroups; g++) {
    x->gstart[g] = g == 0 ? 0 : BK_CLAMP(x->gstart[g], x->gstart[g - 1], x->n);
  }
  int y = 0;
  for (int g = 0; g < group_count(x); g++) {
    if (x->ngroups > 0) {
      x->gy[g] = y;
    }
    const int count = group_end(x, g) - group_start(x, g);
    y += x->group_h + (count + cols - 1) / cols * x->tile_h;
  }
  x->content_h = y;
  const double maxv = BK_MAX(0, x->content_h - x->view_h);
  if (x->vvalue > maxv) {
    x->vvalue = maxv;
  }
  if (x->vvalue < 0) {
    x->vvalue = 0;
  }
}

/* An item's rect in window coordinates (raster); the tile without margins
 * in a grid, the row in a list. */
static void item_rect(AwraWidget *w, int i, int *rx, int *ry, int *rw, int *rh)
{
  CollExt *x = CX(w);
  const int top = w->y + x->header_h - (int)x->vvalue + (int)item_top(x, i);
  if (x->layout == AWRA_COLLECTION_GRID) {
    const int col = (i - group_start(x, group_of(x, i))) % x->grid_cols;
    const int x0 = (int)floor(col * x->col_w + 0.5), x1 = (int)floor((col + 1) * x->col_w + 0.5);
    const int m = awra_px(TILE_MARGIN);
    *rx = w->x + lead_inset(x) + x0 + m;
    *ry = top + m;
    *rw = x1 - x0 - 2 * m;
    *rh = x->tile_h - 2 * m;
  }
  else {
    *rx = w->x + lead_inset(x);
    *ry = top;
    *rw = BK_MAX(0, w->w - lead_inset(x) - side_inset(x));
    *rh = x->tile_h - awra_px(x->row_gap);
  }
}

/* The index of the item at a window point, -1 in the blank; content: the
 * point is on what the item shows (tile, or the name cell's content). */
/* Columns and tiles are laid out left to right; right to left their
 * children are mirrored (awra_allocate) and so are the header, the band
 * and the indicator it draws, and pointer positions mapped back. */
static int index_at(AwraWidget *w, int px, int py, bool *r_content)
{
  px = awra_mirror_px(w, px);
  CollExt *x = CX(w);
  if (r_content) {
    *r_content = false;
  }
  if (px < w->x || px >= w->x + w->w || py < w->y + x->header_h || py >= w->y + w->h) {
    return -1;
  }
  const double cy = py - (w->y + x->header_h) + x->vvalue;
  /* within its group, below the heading (the heading is blank) */
  const int g = group_at_y(x, cy);
  const double ly = cy - group_top(x, g) - x->group_h;
  if (ly < 0 || x->tile_h <= 0) {
    return -1;
  }
  const int row = (int)(ly / x->tile_h);
  int i;
  if (x->layout == AWRA_COLLECTION_GRID) {
    const int gx = px - w->x - lead_inset(x);
    const int col = x->col_w > 0 ? (int)(gx / x->col_w) : -1;
    if (gx < 0 || col < 0 || col >= x->grid_cols) {
      return -1;
    }
    i = group_start(x, g) + row * x->grid_cols + col;
  }
  else {
    i = group_start(x, g) + row;
    /* the sides are blank */
    if (px < w->x + lead_inset(x) || px >=w->x + w->w - side_inset(x)) {
      return -1;
    }
    /* the gap below a row is blank */
    if (x->row_gap > 0 && ly - (double)row * x->tile_h >= x->tile_h - awra_px(x->row_gap)) {
      return -1;
    }
  }
  if (i < 0 || i >= group_end(x, g)) {
    return -1;
  }
  int rx, ry, rw, rh;
  item_rect(w, i, &rx, &ry, &rw, &rh);
  if (x->layout == AWRA_COLLECTION_GRID) {
    if (px < rx || px >= rx + rw || py < ry || py >= ry + rh) {
      return -1;
    }
    if (r_content) {
      *r_content = true;
    }
    return i;
  }
  if (r_content && x->whole_rows) {
    *r_content = true;
  }
  else if (r_content && i >= x->first && i < x->first + x->nvis) {
    /* the first column's content: from the cell start to its natural width */
    const Bound *b = &x->vis[i - x->first];
    int c0 = -1;
    for (int c = 0; c < x->ncols && c0 < 0; c++) {
      if (x->cols[c].visible) {
        c0 = c;
      }
    }
    if (c0 >= 0 && b->cells && b->cells[c0]) {
      AwraWidget *cell = b->cells[c0];
      int mn, nat;
      awra_measure(cell, AWRA_ORIENTATION_HORIZONTAL, -1, &mn, &nat);
      const int cx0 = cell->x, cx1 = cell->x + BK_MIN(nat, cell->w);
      *r_content = px >= cx0 && px < cx1 && py >= cell->y && py < cell->y + cell->h;
    }
  }
  return i;
}

/* ----------------------------------------------------------------------- */
/* Binding */

static AwraWidget *take_cell(AwraWidget *w, int c)
{
  CollExt *x = CX(w);
  if (x->npool[c] > 0) {
    AwraWidget *cell = x->pool[c][--x->npool[c]];
    awra_widget_set_visible(cell, true);
    return cell;
  }
  AwraWidget *cell = x->setup ? x->setup(w, x->layout == AWRA_COLLECTION_GRID ? -1 : c, x->data) : NULL;
  if (!cell) {
    cell = awra_label_new("");
  }
  awra_child_insert(w, cell, -1);
  awra_widget_unref(cell); /* the view holds it */
  return cell;
}

static void give_cell(AwraWidget *w, int c, AwraWidget *cell)
{
  CollExt *x = CX(w);
  if (x->npool[c] == x->cappool[c]) {
    x->cappool[c] = x->cappool[c] ? x->cappool[c] * 2 : 16;
    x->pool[c] = (AwraWidget **)realloc(x->pool[c], sizeof(AwraWidget *) * x->cappool[c]);
  }
  x->pool[c][x->npool[c]++] = cell;
  awra_widget_set_visible(cell, false);
}

static int ncells(const CollExt *x)
{
  return x->layout == AWRA_COLLECTION_GRID ? 1 : BK_MAX(1, x->ncols);
}

static void unbind_one(AwraWidget *w, Bound *b)
{
  CollExt *x = CX(w);
  if (!b->cells) {
    return;
  }
  const int nc = ncells(x);
  for (int c = 0; c < nc; c++) {
    if (b->cells[c]) {
      if (x->unbind) {
        x->unbind(w, b->cells[c], x->layout == AWRA_COLLECTION_GRID ? -1 : c, b->index, x->data);
      }
      give_cell(w, c, b->cells[c]);
    }
  }
  free(b->cells);
  b->cells = NULL;
}

static void bind_one(AwraWidget *w, Bound *b, int index)
{
  CollExt *x = CX(w);
  const int nc = ncells(x);
  b->index = index;
  b->cells = (AwraWidget **)calloc((size_t)nc, sizeof(AwraWidget *));
  for (int c = 0; c < nc; c++) {
    const bool grid = x->layout == AWRA_COLLECTION_GRID;
    if (!grid && x->ncols && !x->cols[c].visible) {
      continue;
    }
    b->cells[c] = take_cell(w, c);
    if (x->bind) {
      x->bind(w, b->cells[c], grid ? -1 : c, index, x->data);
    }
  }
}

static void unbind_all(AwraWidget *w)
{
  CollExt *x = CX(w);
  /* the last first: the rows bound next take their cells back in the same
   * places, and one that shows what it showed has nothing to lay out */
  for (int k = x->nvis - 1; k >= 0; k--) {
    unbind_one(w, &x->vis[k]);
  }
  x->nvis = 0;
  x->first = 0;
}

/* Drops every cell (layout or columns changed: the factory builds new ones). */
static void drop_pools(AwraWidget *w)
{
  CollExt *x = CX(w);
  unbind_all(w);
  for (int c = 0; c < x->ncols + 1; c++) {
    for (int k = 0; k < x->npool[c]; k++) {
      awra_child_remove(w, x->pool[c][k]);
    }
    x->npool[c] = 0;
  }
}

static void ensure_pools(AwraWidget *w)
{
  CollExt *x = CX(w);
  const int n = x->ncols + 1;
  x->pool = (AwraWidget ***)realloc(x->pool, sizeof(AwraWidget **) * n);
  x->npool = (int *)realloc(x->npool, sizeof(int) * n);
  x->cappool = (int *)realloc(x->cappool, sizeof(int) * n);
  x->titles = (AwraTextLayout **)realloc(x->titles, sizeof(AwraTextLayout *) * n);
  x->pool[n - 1] = NULL;
  x->npool[n - 1] = 0;
  x->cappool[n - 1] = 0;
  x->titles[n - 1] = NULL;
}

static void place_cells(AwraWidget *w, Bound *b)
{
  CollExt *x = CX(w);
  int rx, ry, rw, rh;
  item_rect(w, b->index, &rx, &ry, &rw, &rh);
  if (x->layout == AWRA_COLLECTION_GRID) {
    const int p = awra_px(TILE_PAD);
    if (b->cells[0]) {
      awra_allocate(b->cells[0], rx + p, ry + p, BK_MAX(0, rw - 2 * p), BK_MAX(0, rh - 2 * p));
    }
    return;
  }
  const int px = awra_px(CELL_PAD_X), py = awra_px(CELL_PAD_Y);
  for (int c = 0; c < x->ncols; c++) {
    if (!b->cells[c]) {
      continue;
    }
    const Column *col = &x->cols[c];
    awra_allocate(b->cells[c], w->x + col->x + px, ry + py, BK_MAX(0, col->w - 2 * px),
                  BK_MAX(0, rh - 2 * py));
  }
}

static void update_window(AwraWidget *w)
{
  CollExt *x = CX(w);
  int first = 0, last = -1;
  if (x->n > 0 && x->tile_h > 0 && x->view_h > 0) {
    first = first_item_from(x, x->vvalue);
    last = BK_MIN(x->n - 1, last_item_to(x, x->vvalue + x->view_h - 1));
  }
  const int nnew = last >= first ? last - first + 1 : 0;
  Bound *nv = (Bound *)calloc((size_t)BK_MAX(1, nnew), sizeof(Bound));
  /* keep what stays visible, unbind the rest */
  for (int k = 0; k < x->nvis; k++) {
    Bound *b = &x->vis[k];
    if (b->cells && b->index >= first && b->index <= last) {
      nv[b->index - first] = *b;
      b->cells = NULL;
    }
    else {
      unbind_one(w, b);
    }
  }
  free(x->vis);
  x->vis = nv;
  x->first = first;
  x->nvis = nnew;
  for (int k = 0; k < nnew; k++) {
    if (!nv[k].cells) {
      bind_one(w, &nv[k], first + k);
    }
    place_cells(w, &nv[k]);
  }
}

static void coll_measure(AwraWidget *w, int o, int for_size, int *r_min, int *r_nat)
{
  CollExt *x = CX(w);
  if (o == AWRA_ORIENTATION_HORIZONTAL) {
    *r_min = awra_px(x->layout == AWRA_COLLECTION_GRID ? x->item_w + 2 * (TILE_PAD + TILE_MARGIN) : 0);
    *r_nat = *r_min;
  }
  else {
    *r_min = compute_header_h(x);
    *r_nat = *r_min;
  }
}

static bool on_scrollbar(AwraWidget *w, int px, int py);

/* What a still pointer is over once the items moved under it. */
static void hover_again(AwraWidget *w)
{
  CollExt *x = CX(w);
  BKContext *ctx = bk_ctx(w);
  if (!ctx || !awra_hovered(w) || x->band || x->dnd || x->moving) {
    return;
  }
  const int px = ctx->pointer_x, py = ctx->pointer_y;
  const int i = on_scrollbar(w, px, py) ? -1 : index_at(w, px, py, NULL);
  if (i != x->hover) {
    x->hover = i;
    awra_invalidate(w);
  }
}

static void coll_allocate(AwraWidget *w)
{
  compute_geometry(w);
  update_window(w);
  hover_again(w);
}

/* ----------------------------------------------------------------------- */
/* Painting */

/* GtkListBase's focus: its focused row; before there is one, its first
 * row (GTK 4.22 rings it, and moving the cursor onto it keeps the focus
 * where it is) */
static int focus_row(const CollExt *x)
{
  return x->cursor >= 0 ? x->cursor : x->n > 0 ? (x->nvis > 0 ? x->first : 0) : -1;
}

static void paint_item_bg(AwraWidget *w, AwraDraw *d, int i)
{
  CollExt *x = CX(w);
  const AwraTokens *t = awra_tokens();
  const bool selected = i < x->sel_cap && x->sel[i];
  const bool hover = i == x->hover && awra_hovered(w);
  const bool drop = i == x->drop;
  int rx, ry, rw, rh;
  item_rect(w, i, &rx, &ry, &rw, &rh);
  AwraBox b = {(float)rx, (float)ry, (float)rw, (float)rh};
  const bool grid = x->layout == AWRA_COLLECTION_GRID;
  const float radius = awra_pxf(grid ? 8 : 4);
  if (selected || drop) {
    awra_paint_rbox(d, b, radius, &t->selection, 0, NULL);
    if (grid) {
      AwraRGBA line = awra_with_alpha(t->focus_ring, t->focus_ring.a * 0.28f);
      awra_paint_rbox(d, b, radius, NULL, awra_pxf(1), &line);
    }
  }
  else if (hover) {
    awra_paint_rbox(d, b, radius, grid ? &t->control_cap_hover : &t->control_cap_hover, 0, NULL);
  }
  if (drop) {
    awra_paint_rbox(d, b, awra_pxf(8), NULL, awra_pxf(2), &t->focus_ring);
  }
  if (i == focus_row(x) && awra_focus_visible(w)) {
    awra_paint_rbox(d, b, radius, NULL, awra_pxf(2), &t->focus_ring);
  }
}

/* A column's header with its left edge at `left` (raster, relative to the
 * view, left to right). */
static void paint_header(AwraWidget *w, AwraDraw *d, int c, int left, bool hov)
{
  CollExt *x = CX(w);
  const Column *col = &x->cols[c];
  if (!col->visible || col->w <= 0) {
    return;
  }
  const AwraTokens *t = awra_tokens();
  AwraFont f = header_font();
  const float asc = awra_font_ascent(&f);
  const float lh = awra_font_line_height(&f);
  const int pt = awra_px(4), pb = awra_px(8);
  const float inner = (float)(x->header_h - pt - pb);
  AwraBox hb = awra_mirror_box(w, (AwraBox){(float)(w->x + left), (float)w->y, (float)col->w, (float)x->header_h});
  if (hov) {
    awra_paint_rbox(d, hb, awra_pxf(7), &t->control_cap_hover, 0, NULL);
  }
  AwraRGBA color = hov ? t->foreground : t->muted;
  const char *title = col->title ? col->title : "";
  const float tw = awra_text_width(&f, title, (int)strlen(title));
  const bool rtl = awra_widget_rtl(w);
  /* the title starts the header (at its right, right to left), the sort arrow after it */
  const float tx = rtl ? hb.x + hb.w - awra_px(CELL_PAD_X) - tw : hb.x + awra_px(CELL_PAD_X);
  /* GtkLabel: floor ((height - logical.height) * yalign), the logical
   * height in whole pixels (pango_layout_get_pixel_extents) */
  const float base = w->y + pt + floorf((inner - ceilf(lh)) * 0.5f) + asc;
  bk_clip_push((int)hb.x, (int)hb.y, (int)hb.w, (int)hb.h);
  awra_draw_text(d, &f, tx, base, title, (int)strlen(title), &color);
  if (c == x->sort_col && !x->sort_hidden) {
    const int s = awra_px(16);
    awra_paint_icon(d, x->sort_desc ? "pan-down-symbolic" : "pan-up-symbolic",
                    rtl ? tx - awra_px(6) - s : tx + tw + awra_px(6), w->y + pt + floorf((inner - s) * 0.5f),
                    s, &color);
  }
  bk_clip_pop();
}

/* A group's heading: its title where the names start, then a line to the
 * view's end (Windows Explorer's groups). */
static void paint_group(AwraWidget *w, AwraDraw *d, int g)
{
  CollExt *x = CX(w);
  const char *title = x->gtitle[g] ? x->gtitle[g] : "";
  const AwraTokens *t = awra_tokens();
  AwraFont f = awra_font_for(AWRA_TYPOGRAPHY_BODY);
  f.weight = 600;
  const float asc = awra_font_ascent(&f), lh = awra_font_line_height(&f);
  const float top = (float)(w->y + x->header_h - x->vvalue + x->gy[g]);
  /* the text in the heading's lower part, close to its rows */
  const float text_top = top + x->group_h - awra_px(8) - ceilf(lh);
  const float base = floorf(text_top) + asc;
  int left = lead_inset(x) + awra_px(TILE_MARGIN + TILE_PAD);
  if (x->layout == AWRA_COLLECTION_LIST) {
    left = awra_px(CELL_PAD_X);
    for (int k = 0; k < x->ncols; k++) {
      const Column *col = &x->cols[x->order[k]];
      if (col->visible && col->w > 0) {
        left += col->x;
        break;
      }
    }
  }
  const float tw = awra_text_width(&f, title, (int)strlen(title));
  const bool rtl = awra_widget_rtl(w);
  const float tx = rtl ? w->x + w->w - left - tw : w->x + left;
  awra_draw_text(d, &f, tx, base, title, (int)strlen(title), &t->foreground);
  const float gap = awra_pxf(12), end = awra_pxf(TILE_MARGIN + 4) + (float)side_inset(x);
  const float lx0 = (float)left + tw + gap, lx1 = (float)w->w - end;
  if (lx1 > lx0) {
    const AwraRGBA line = t->high_contrast ? t->outline : t->separator;
    const float ly = floorf(text_top + ceilf(lh) * 0.5f);
    AwraBox b = awra_mirror_box(w, (AwraBox){(float)w->x + lx0, ly, lx1 - lx0, awra_pxf(1)});
    awra_paint_rect(d, b, &line);
  }
}

static void coll_draw(AwraWidget *w, AwraDraw *d)
{
  CollExt *x = CX(w);
  bk_clip_push(w->x, w->y + x->header_h, w->w, x->view_h);
  for (int g = 0; g < x->ngroups; g++) {
    if (x->gy[g] + x->group_h > x->vvalue && x->gy[g] < x->vvalue + x->view_h) {
      paint_group(w, d, g);
    }
  }
  for (int k = 0; k < x->nvis; k++) {
    paint_item_bg(w, d, x->vis[k].index);
  }
  bk_clip_pop();
  if (x->header_h > 0) {
    for (int c = 0; c < x->ncols; c++) {
      if (!(x->moving && c == x->press_col)) {
        paint_header(w, d, c, x->cols[c].x, c == x->header_hover && awra_hovered(w));
      }
    }
    if (x->moving) {
      /* the carried header, over the others, where the pointer holds it */
      paint_header(w, d, x->press_col, x->move_x, true);
    }
  }
}

/* The indicator's trough and slider lengths, raster px. */
static void bar_lengths(const CollExt *x, float *r_trough, float *r_len)
{
  const float trough = (float)x->view_h - awra_pxf(4);
  const float len = roundf(trough * (float)x->view_h / (float)x->content_h);
  *r_trough = trough;
  *r_len = fminf(fmaxf(len, awra_pxf(40)), trough);
}

static void coll_draw_over(AwraWidget *w, AwraDraw *d)
{
  CollExt *x = CX(w);
  const AwraTokens *t = awra_tokens();
  if (x->band || x->band_strength > 0.0f) {
    const double top = w->y + x->header_h - x->vvalue;
    const double bx0 = fmin(x->band_x0, x->band_x1), bx1 = fmax(x->band_x0, x->band_x1);
    const double by0 = fmin(x->band_y0, x->band_y1), by1 = fmax(x->band_y0, x->band_y1);
    AwraBox b = awra_mirror_box(w, (AwraBox){(float)(w->x + bx0), (float)(top + by0), (float)(bx1 - bx0),
                                             (float)(by1 - by0)});
    bk_clip_push(w->x, w->y + x->header_h, w->w, x->view_h);
    if (x->band_styled) {
      const float k = x->band ? 1.0f : x->band_strength;
      const AwraRGBA base = x->band_accent ? t->accent : t->focus_ring;
      const AwraRGBA fill = awra_with_alpha(base, base.a * x->band_fill * k);
      const AwraRGBA edge = awra_with_alpha(base, base.a * x->band_border * k);
      awra_paint_rbox(d, b, awra_pxf(x->band_radius), &fill, awra_pxf(1), &edge);
    }
    else {
      AwraRGBA fill = awra_with_alpha(t->focus_ring, 0.15f);
      awra_paint_rbox(d, b, awra_pxf(6), &fill, awra_pxf(1), &t->focus_ring);
    }
    bk_clip_pop();
  }
  /* the overlay indicator, as GTK draws a scrolled window's: GtkRange's
   * whole-pixel slider (trough less its 2 + 2 px margins, at least 40 px),
   * 5 px wide with a 1 px edge of the foreground at .4 (as measured on
   * GTK 4.22 under Awra 1), the inside nearly clear */
  if (x->content_h > x->view_h && x->bar_t > 0.0f) {
    float trough, len;
    bar_lengths(x, &trough, &len);
    const float pos = floorf((float)(x->vvalue / (x->content_h - x->view_h)) * (trough - len));
    /* GTK's default theme: its own foreground, white in the dark variant */
    const float ink = awra_style_is_dark() ? 1.0f : 0.0f;
    AwraRGBA edge = {ink, ink, ink, 1.0f}, inside = edge;
    edge.a *= 0.4f * x->bar_t;
    inside.a *= 0.027f * x->bar_t;
    const float bw = awra_pxf(5);
    awra_paint_rbox(d, awra_mirror_box(w, (AwraBox){w->x + w->w - bw, w->y + x->header_h + pos, bw, len}),
                    bw * 0.5f, &inside, awra_pxf(1), &edge);
  }
}

/* ----------------------------------------------------------------------- */
/* Scrolling */

static void bar_dirty(AwraWidget *w)
{
  BKContext *ctx = bk_ctx(w);
  if (ctx) {
    bk_node_dirty(w, bk_rect((int)awra_mirror_x(w, (float)(w->x + w->w - awra_px(16)), (float)awra_px(16)), w->y,
                             awra_px(16), w->h));
  }
}

static bool conceal_tick(void *data);

static bool fade_tick(AwraWidget *w, double dt, void *data)
{
  (void)dt;
  (void)data;
  CollExt *x = CX(w);
  const double t = fmin(1.0, (awra_now_ms() - x->bar_start) / 1000.0);
  const double e = 1.0 - pow(1.0 - t, 3.0); /* gtk_progress_tracker_get_ease_out_cubic */
  x->bar_t = (float)(x->bar_from + (x->bar_to - x->bar_from) * e);
  /* indicator_set_fade: visible, it checks every 500 ms from this frame on */
  if (x->bar_t > 0.0f && !x->conceal_timer) {
    x->conceal_timer = awra_timeout_add(500, conceal_tick, w, NULL);
  }
  bar_dirty(w);
  if (t >= 1.0) {
    x->fade_tick = 0;
    return false;
  }
  return true;
}

static void bar_fade(AwraWidget *w, float target);

static bool conceal_tick(void *data)
{
  AwraWidget *w = (AwraWidget *)data;
  CollExt *x = CX(w);
  /* maybe_hide_indicator */
  if (awra_now_ms() - x->bar_scrolled >= 2000.0 && !x->bar_over && !x->press_scrollbar) {
    bar_fade(w, 0.0f);
  }
  if (x->bar_t <= 0.0f && x->bar_to <= 0.0f) {
    x->conceal_timer = 0;
    return false;
  }
  return true;
}

/* indicator_start_fade */
static void bar_fade(AwraWidget *w, float target)
{
  CollExt *x = CX(w);
  if (x->bar_to == target) {
    return;
  }
  x->bar_to = target;
  if (target != 0.0f) {
    x->bar_scrolled = awra_now_ms();
  }
  if (awra_style_reduced_motion()) {
    x->bar_t = target;
    if (target > 0.0f && !x->conceal_timer) {
      x->conceal_timer = awra_timeout_add(500, conceal_tick, w, NULL);
    }
    bar_dirty(w);
    return;
  }
  x->bar_from = x->bar_t;
  x->bar_start = awra_now_ms();
  if (!x->fade_tick) {
    x->fade_tick = awra_widget_add_tick(w, fade_tick, NULL, NULL);
  }
}

/* the value changed (indicator_value_changed) */
static void show_bar(AwraWidget *w)
{
  CollExt *x = CX(w);
  if (x->content_h <= x->view_h) {
    return;
  }
  x->bar_scrolled = awra_now_ms();
  bar_fade(w, 1.0f);
}

static void move_to_value(AwraWidget *w, double v)
{
  CollExt *x = CX(w);
  const double maxv = BK_MAX(0, x->content_h - x->view_h);
  v = v < 0 ? 0 : v > maxv ? maxv : v;
  if (v == x->vvalue) {
    return;
  }
  x->vvalue = v;
  show_bar(w);
  awra_queue_allocate(w);
  awra_invalidate(w);
  awra_emit_simple(w, AWRA_SIGNAL_VALUE_CHANGED);
}

/* A wheel's notch stops carrying: something else places the view. */
static void glide_stop(CollExt *x)
{
  const unsigned id = x->glide_tick;
  x->glide_tick = 0;
  awra_widget_remove_tick(id);
}

static void scroll_to_value(AwraWidget *w, double v)
{
  glide_stop(CX(w));
  move_to_value(w, v);
}

static bool glide_tick(AwraWidget *w, double dt, void *data)
{
  (void)data;
  CollExt *x = CX(w);
  /* the content may have got shorter on the way */
  x->glide_to = fmin(x->glide_to, (double)BK_MAX(0, x->content_h - x->view_h));
  const double v = awra_glide(x->vvalue, x->glide_to, dt);
  const bool more = v != x->glide_to;
  if (!more) {
    x->glide_tick = 0;
  }
  move_to_value(w, v);
  return more;
}

static int coll_scroll(AwraWidget *w, BKEvent *e)
{
  CollExt *x = CX(w);
  if (x->content_h <= x->view_h) {
    return 0;
  }
  /* GTK: a step is page_size^(2/3) (logical) pixels */
  const double k = awra_scale();
  const double by = -e->wheel_y * pow((double)BK_MAX(1, x->view_h) / k, 2.0 / 3.0) * k;
  const double maxv = x->content_h - x->view_h;
  /* notches add up; the other way starts from what shows */
  const bool on = x->glide_tick && (x->glide_to - x->vvalue) * by > 0;
  const double to = fmin(fmax((on ? x->glide_to : x->vvalue) + by, 0.0), maxv);
  /* a touchpad's fractions of a notch are a motion already */
  const bool notch = e->wheel_y == floorf(e->wheel_y);
  if (!notch || awra_style_reduced_motion() || !awra_widget_mapped(w)) {
    scroll_to_value(w, to);
    return 1;
  }
  x->glide_to = to;
  if (!x->glide_tick && to != x->vvalue) {
    x->glide_tick = awra_widget_add_tick(w, glide_tick, NULL, NULL);
  }
  return 1;
}

static void reveal_index(AwraWidget *w, int i)
{
  CollExt *x = CX(w);
  if (i < 0 || i >= x->n || x->tile_h <= 0) {
    return;
  }
  const double row_top = item_top(x, i), bottom = row_top + x->tile_h;
  /* a group's first row shows with its heading */
  const int g = group_of(x, i);
  const double top = i - group_start(x, g) < per_row(x) ? group_top(x, g) : row_top;
  if (top < x->vvalue) {
    scroll_to_value(w, top);
  }
  else if (bottom > x->vvalue + x->view_h) {
    scroll_to_value(w, bottom - x->view_h);
  }
}

/* ----------------------------------------------------------------------- */
/* Selection */

static void ensure_sel(CollExt *x)
{
  if (x->sel_cap < x->n) {
    const int cap = BK_MAX(x->n, 64);
    x->sel = (uint8_t *)realloc(x->sel, (size_t)cap);
    memset(x->sel + x->sel_cap, 0, (size_t)(cap - x->sel_cap));
    x->sel_cap = cap;
  }
}

static void set_sel(CollExt *x, int i, bool on)
{
  if (i < 0 || i >= x->n) {
    return;
  }
  ensure_sel(x);
  if ((bool)x->sel[i] != on) {
    x->sel[i] = on;
    x->sel_count += on ? 1 : -1;
  }
}

static void clear_sel(CollExt *x)
{
  if (x->sel) {
    memset(x->sel, 0, (size_t)x->sel_cap);
  }
  x->sel_count = 0;
}

static void coll_emit_selection(AwraWidget *w)
{
  awra_invalidate(w);
  awra_emit_text(w, AWRA_SIGNAL_NOTIFY, "selection");
}

static void move_cursor(AwraWidget *w, int to, int mods)
{
  CollExt *x = CX(w);
  if (x->n == 0) {
    return;
  }
  const int from = x->cursor;
  to = BK_CLAMP(to, 0, x->n - 1);
  x->cursor = to;
  if (mods & BK_SHIFT) {
    if (x->anchor < 0) {
      x->anchor = from >= 0 ? from : to;
    }
    const int a = x->anchor;
    if (!(mods & BK_CTRL)) {
      clear_sel(x);
    }
    for (int i = BK_MIN(a, to); i <= BK_MAX(a, to); i++) {
      set_sel(x, i, true);
    }
  }
  else if (!(mods & BK_CTRL)) {
    clear_sel(x);
    set_sel(x, to, true);
    x->anchor = to;
  }
  reveal_index(w, to);
  coll_emit_selection(w);
}

static void click_select(AwraWidget *w, int i, int mods)
{
  CollExt *x = CX(w);
  if (mods & BK_SHIFT) {
    move_cursor(w, i, mods);
    return;
  }
  if (mods & BK_CTRL) {
    ensure_sel(x);
    set_sel(x, i, !x->sel[i]);
    x->cursor = i;
    x->anchor = i;
    coll_emit_selection(w);
    return;
  }
  move_cursor(w, i, 0);
}

/* the rubberband: every item crossing the band, against the selection at
 * the press (Ctrl inverts them, Shift adds them, otherwise they replace it) */
static void band_apply(AwraWidget *w)
{
  CollExt *x = CX(w);
  ensure_sel(x);
  const double bx0 = fmin(x->band_x0, x->band_x1), bx1 = fmax(x->band_x0, x->band_x1);
  const double by0 = fmin(x->band_y0, x->band_y1), by1 = fmax(x->band_y0, x->band_y1);
  const bool ctrl = x->press_mods & BK_CTRL, shift = x->press_mods & BK_SHIFT;
  const uint8_t *kept = ctrl || shift ? x->band_initial : NULL;
  const bool some = x->tile_h > 0 && x->n > 0;
  const int i0 = some ? first_item_from(x, BK_MAX(0, by0)) : 0, i1 = some ? BK_MIN(x->n - 1, last_item_to(x, by1)) : -1;
  int count = 0;
  bool changed = false;
  for (int i = 0; i < x->n; i++) {
    uint8_t on = kept ? kept[i] : 0;
    if (i >= i0 && i <= i1) {
      int rx, ry, rw, rh;
      item_rect(w, i, &rx, &ry, &rw, &rh);
      /* to content coordinates */
      const double cx0 = rx - w->x, cy0 = ry - (w->y + x->header_h - x->vvalue);
      double ix0 = cx0, ix1 = cx0 + rw;
      if (x->layout == AWRA_COLLECTION_LIST && !x->whole_rows) {
        /* a row is its name: the band must reach the first column's text */
        ix0 = x->ncols ? x->cols[0].x : 0;
        ix1 = x->ncols ? x->cols[0].x + x->cols[0].w : rw;
      }
      if (ix1 >= bx0 && ix0 <= bx1 && cy0 + rh >= by0 && cy0 <= by1) {
        on = ctrl ? !on : 1;
      }
    }
    changed |= x->sel[i] != on;
    x->sel[i] = on;
    count += on != 0;
  }
  x->sel_count = count;
  if (changed) {
    coll_emit_selection(w);
  }
  else {
    awra_invalidate(w); /* the band itself moved */
  }
}

static bool edge_tick(AwraWidget *w, double dt, void *data)
{
  (void)data;
  CollExt *x = CX(w);
  if (!x->band) {
    x->edge_tick = 0;
    return false;
  }
  const int top = w->y + x->header_h, bottom = w->y + w->h;
  double dv = 0;
  if (x->last_y < top + awra_px(EDGE_SCROLL)) {
    dv = -(top + awra_px(EDGE_SCROLL) - x->last_y) * 0.5;
  }
  else if (x->last_y > bottom - awra_px(EDGE_SCROLL)) {
    dv = (x->last_y - (bottom - awra_px(EDGE_SCROLL))) * 0.5;
  }
  if (dv != 0) {
    const double old = x->vvalue;
    scroll_to_value(w, x->vvalue + dv * fmin(dt, 50.0) / 16.0);
    if (x->vvalue != old) {
      x->band_y1 = x->last_y - (w->y + x->header_h) + x->vvalue;
      band_apply(w);
    }
  }
  return true;
}

/* ----------------------------------------------------------------------- */
/* Input */

static int header_column_at(AwraWidget *w, int px, int py, bool *r_edge)
{
  px = awra_mirror_px(w, px);
  CollExt *x = CX(w);
  if (r_edge) {
    *r_edge = false;
  }
  if (x->header_h <= 0 || py < w->y || py >= w->y + x->header_h) {
    return -1;
  }
  for (int c = 0; c < x->ncols; c++) {
    const Column *col = &x->cols[c];
    if (!col->visible) {
      continue;
    }
    const int x0 = w->x + col->x, x1 = x0 + col->w;
    if (px >= x0 && px < x1) {
      if (r_edge) {
        *r_edge = col->resizable && px >= x1 - awra_px(4) && !col->expand;
      }
      return c;
    }
  }
  return -1;
}

static bool on_scrollbar(AwraWidget *w, int px, int py)
{
  CollExt *x = CX(w);
  return x->content_h > x->view_h && awra_mirror_px(w, px) >= w->x + w->w - awra_px(10) &&
         py >= w->y + x->header_h;
}

/* The place in `order` of a column (-1: none). */
static int order_pos(const CollExt *x, int c)
{
  for (int k = 0; k < x->ncols; k++) {
    if (x->order[k] == c) {
      return k;
    }
  }
  return -1;
}

/* The next shown column from place k in `order`, going by step (-1: none). */
static int shown_neighbour(const CollExt *x, int k, int step)
{
  for (int j = k + step; j >= 0 && j < x->ncols; j += step) {
    const Column *n = &x->cols[x->order[j]];
    if (n->visible && n->w > 0) {
      return j;
    }
  }
  return -1;
}

/* The carried header follows the pointer and takes a neighbour's place
 * once its middle passes the neighbour's middle (Windows Explorer's). */
static void move_column(AwraWidget *w, int px)
{
  CollExt *x = CX(w);
  const int c = x->press_col;
  const Column *col = &x->cols[c];
  x->move_x = BK_CLAMP(awra_mirror_px(w, px) - w->x - x->move_grab, lead_inset(x),
                       BK_MAX(lead_inset(x), w->w - side_inset(x) - col->w));
  const int mid = x->move_x + col->w / 2;
  bool moved = false;
  for (int guard = 0; guard < x->ncols; guard++) {
    const int k = order_pos(x, c);
    const int right = shown_neighbour(x, k, 1), left = shown_neighbour(x, k, -1);
    int to = -1;
    if (right >= 0) {
      const Column *n = &x->cols[x->order[right]];
      if (mid > n->x + n->w / 2) {
        to = right;
      }
    }
    if (to < 0 && left >= 0) {
      const Column *n = &x->cols[x->order[left]];
      if (mid < n->x + n->w / 2) {
        to = left;
      }
    }
    if (to < 0) {
      break;
    }
    if (to > k) {
      memmove(&x->order[k], &x->order[k + 1], sizeof(int) * (size_t)(to - k));
    }
    else {
      memmove(&x->order[to + 1], &x->order[to], sizeof(int) * (size_t)(k - to));
    }
    x->order[to] = c;
    compute_columns(w);
    moved = true;
  }
  if (moved) {
    awra_queue_allocate(w);
  }
  awra_invalidate(w);
}

static int coll_press(AwraWidget *w, BKEvent *e)
{
  CollExt *x = CX(w);
  BKContext *ctx = bk_ctx(w);
  x->press_dbl = ctx && ctx->last_click_node == NULL;
  glide_stop(x); /* what is pressed stays under the pointer */
  x->press_mods = e->mods;
  x->press_x = e->x;
  x->press_y = e->y;
  x->press_v = x->vvalue;
  x->band = false;
  x->dnd = false;
  x->resize_col = -1;
  x->moving = false;
  x->press_scrollbar = false;
  x->press_header = false;
  bool edge = false;
  const int hc = header_column_at(w, e->x, e->y, &edge);
  if (hc >= 0) {
    x->press_header = true;
    x->press_col = hc;
    if (edge) {
      x->resize_col = hc;
      x->resize_w0 = x->cols[hc].w;
    }
    return 1;
  }
  if (on_scrollbar(w, e->x, e->y)) {
    x->press_scrollbar = true;
    /* the trough brings the slider there, then it is dragged */
    float trough, len;
    bar_lengths(x, &trough, &len);
    const double range = x->content_h - x->view_h, room = trough - len;
    const double at = e->y - (w->y + x->header_h), pos = x->vvalue / range * room;
    if (room > 0 && (at < pos || at > pos + len)) {
      scroll_to_value(w, (at - len / 2.0) / room * range);
      x->press_v = x->vvalue;
    }
    show_bar(w);
    return 1;
  }
  bool content = false;
  const int i = index_at(w, e->x, e->y, &content);
  x->press_index = i;
  x->press_content = content;
  x->press_selected = i >= 0 && i < x->sel_cap && x->sel[i];
  if (i >= 0 && x->press_dbl && !(e->mods & (BK_CTRL | BK_SHIFT))) {
    awra_emit_index(w, AWRA_SIGNAL_ACTIVATE, i);
    x->press_index = -2; /* consumed */
    return 1;
  }
  /* select at once, unless the press may start dragging the selection */
  if (i >= 0 && !(x->press_selected && !(e->mods & (BK_CTRL | BK_SHIFT)))) {
    click_select(w, i, e->mods);
  }
  return 1;
}

static int coll_drag(AwraWidget *w, BKEvent *e)
{
  CollExt *x = CX(w);
  x->last_x = e->x;
  x->last_y = e->y;
  if (x->press_header) {
    if (x->resize_col >= 0) {
      Column *col = &x->cols[x->resize_col];
      const int ddx = awra_widget_rtl(w) ? x->press_x - e->x : e->x - x->press_x;
      col->width = BK_MAX(40, (int)((x->resize_w0 + ddx) / awra_scale()));
      awra_queue_allocate(w);
      awra_invalidate(w);
    }
    else if (x->moving) {
      move_column(w, e->x);
    }
    else if (x->reorderable && abs(e->x - x->press_x) >= awra_px(DRAG_THRESHOLD)) {
      x->moving = true;
      x->header_hover = -1;
      x->move_grab = awra_mirror_px(w, x->press_x) - w->x - x->cols[x->press_col].x;
      move_column(w, e->x);
    }
    return 1;
  }
  if (x->press_scrollbar) {
    /* the slider stays under the pointer, also when it is longer than its share */
    float trough, len;
    bar_lengths(x, &trough, &len);
    const double ratio = trough > len ? (x->content_h - x->view_h) / (double)(trough - len) : 0.0;
    scroll_to_value(w, x->press_v + (e->y - x->press_y) * ratio);
    show_bar(w);
    return 1;
  }
  if (x->press_index == -2 || x->dnd) {
    return 1;
  }
  const int dx = e->x - x->press_x, dy = e->y - x->press_y;
  if (!x->band && dx * dx + dy * dy < awra_px(DRAG_THRESHOLD) * awra_px(DRAG_THRESHOLD)) {
    return 1;
  }
  if (!x->band && x->press_index >= 0 && x->press_content) {
    /* a drag from an item: the application carries it */
    x->dnd = true;
    if (!x->press_selected || (x->press_mods & (BK_CTRL | BK_SHIFT))) {
      /* the press selected it already */
    }
    AwraArgs a = {0};
    a.signal = AWRA_SIGNAL_DRAG_BEGIN;
    a.index = x->press_index;
    a.x = (x->press_x - w->x) / awra_scale();
    a.y = (x->press_y - w->y) / awra_scale();
    a.mods = x->press_mods & (BK_SHIFT | BK_CTRL | BK_ALT);
    awra_emit(w, &a);
    return 1;
  }
  if (!x->band) {
    x->band = true;
    ensure_sel(x);
    free(x->band_initial);
    x->band_initial = (uint8_t *)malloc((size_t)BK_MAX(1, x->n));
    if (x->band_initial && x->n) {
      memcpy(x->band_initial, x->sel, (size_t)x->n);
    }
    x->band_x0 = awra_mirror_px(w, x->press_x) - w->x;
    x->band_y0 = x->press_y - (w->y + x->header_h) + x->press_v;
    if (!x->edge_tick) {
      x->edge_tick = awra_widget_add_tick(w, edge_tick, NULL, NULL);
    }
  }
  x->band_x1 = BK_CLAMP(awra_mirror_px(w, e->x) - w->x, 0, w->w);
  x->band_y1 = BK_CLAMP(e->y - (w->y + x->header_h), 0, x->view_h) + x->vvalue;
  band_apply(w);
  return 1;
}

static void band_fade_anim(AwraWidget *w, double t, void *data)
{
  (void)data;
  CX(w)->band_strength = (float)(1.0 - t);
  awra_invalidate(w);
}

static void band_fade_done(void *data)
{
  AwraWidget *w = (AwraWidget *)data;
  CX(w)->band_strength = 0.0f;
  awra_invalidate(w);
  awra_widget_unref(w);
}

/* It lets go of what it selected rather than blinking out. */
static void band_let_go(AwraWidget *w)
{
  CollExt *x = CX(w);
  const unsigned ms = awra_motion_duration(AWRA_MOTION_FAST);
  if (!x->band_styled || !x->band_fade || ms == 0 || !awra_widget_mapped(w)) {
    x->band_strength = 0.0f;
    return;
  }
  x->band_strength = 1.0f;
  awra_widget_ref(w);
  awra_anim_start(w, ms, band_fade_anim, w, band_fade_done);
}

static int coll_release(AwraWidget *w, BKEvent *e)
{
  CollExt *x = CX(w);
  if (x->press_header) {
    x->press_header = false;
    if (x->moving) {
      x->moving = false;
      x->header_hover = header_column_at(w, e->x, e->y, NULL);
      awra_queue_allocate(w);
      awra_invalidate(w);
      awra_emit_text(w, AWRA_SIGNAL_NOTIFY, "column-order");
      return 1;
    }
    if (x->resize_col < 0 && e->inside) {
      const int c = header_column_at(w, e->x, e->y, NULL);
      if (c >= 0 && c == x->press_col) {
        AwraArgs a = {0};
        a.signal = AWRA_SIGNAL_SELECTED;
        a.index = c;
        a.active = c == x->sort_col ? !x->sort_desc : false;
        awra_emit(w, &a);
      }
    }
    x->resize_col = -1;
    return 1;
  }
  if (x->press_scrollbar) {
    x->press_scrollbar = false;
    return 1;
  }
  if (x->band) {
    x->band = false;
    free(x->band_initial);
    x->band_initial = NULL;
    band_let_go(w);
    awra_invalidate(w);
    return 1;
  }
  if (x->dnd) {
    x->dnd = false;
    return 1;
  }
  if (x->press_index == -2) {
    return 1;
  }
  if (x->press_index >= 0) {
    if (x->press_selected && !(x->press_mods & (BK_CTRL | BK_SHIFT))) {
      click_select(w, x->press_index, 0);
    }
  }
  else if (!(x->press_mods & (BK_CTRL | BK_SHIFT)) && x->sel_count > 0) {
    clear_sel(x);
    coll_emit_selection(w);
  }
  return 1;
}

static int coll_motion(AwraWidget *w, BKEvent *e)
{
  CollExt *x = CX(w);
  int i = index_at(w, e->x, e->y, NULL);
  if (x->layout == AWRA_COLLECTION_GRID || on_scrollbar(w, e->x, e->y)) {
    bool content;
    i = on_scrollbar(w, e->x, e->y) ? -1 : index_at(w, e->x, e->y, &content);
  }
  const int hc = x->moving ? -1 : header_column_at(w, e->x, e->y, NULL);
  if (i != x->hover || hc != x->header_hover) {
    x->hover = i;
    x->header_hover = hc;
    awra_invalidate(w);
  }
  /* GtkScrolledWindow: any motion fades the indicator in; near it, it
   * stays (indicator_set_over) */
  if (x->content_h > x->view_h) {
    x->bar_over = awra_mirror_px(w, e->x) >= w->x + w->w - awra_px(16) && e->y >= w->y + x->header_h;
    bar_fade(w, 1.0f);
  }
  return 0;
}

static int coll_cursor(AwraWidget *w, int px, int py)
{
  bool edge = false;
  if (header_column_at(w, px, py, &edge) >= 0 && edge) {
    return BK_CURSOR_EW;
  }
  return -1;
}

static void coll_leave(AwraWidget *w, const AwraArgs *a, void *data)
{
  CollExt *x = CX(w);
  (void)a;
  (void)data;
  x->bar_over = false;
  if (x->hover >= 0 || x->header_hover >= 0) {
    x->hover = -1;
    x->header_hover = -1;
    awra_invalidate(w);
  }
}

/* Grouped: the item in the same column a row below (dir 1) or above (-1),
 * across a heading into the next group; a shorter row gives its last item. */
static int step_row(const CollExt *x, int i, int dir)
{
  const int cols = per_row(x);
  int g = group_of(x, i);
  const int s = group_start(x, g), e = group_end(x, g);
  const int col = (i - s) % cols, row = (i - s) / cols;
  if (dir > 0 && (row + 1) * cols < e - s) {
    return BK_MIN(e - 1, s + (row + 1) * cols + col);
  }
  if (dir < 0 && row > 0) {
    return s + (row - 1) * cols + col;
  }
  for (g += dir; g >= 0 && g < group_count(x); g += dir) {
    const int s2 = group_start(x, g), e2 = group_end(x, g);
    if (e2 > s2) {
      const int last_row = dir > 0 ? 0 : (e2 - s2 - 1) / cols;
      return BK_MIN(e2 - 1, s2 + last_row * cols + col);
    }
  }
  return i;
}

static int coll_key(AwraWidget *w, BKEvent *e)
{
  CollExt *x = CX(w);
  if (x->n == 0) {
    return 0;
  }
  const int cols = x->layout == AWRA_COLLECTION_GRID ? x->grid_cols : 1;
  const int page = x->tile_h > 0 ? BK_MAX(1, x->view_h / x->tile_h) * cols : cols;
  const int cur = x->cursor >= 0 ? x->cursor : -1;
  const int mods = e->mods & (BK_SHIFT | BK_CTRL);
  int to = -2;
  if (e->mods & BK_ALT) {
    return 0;
  }
  if (bk_keysym_is(e->keysym, "Down")) {
    to = cur < 0 ? 0 : x->ngroups > 0 ? step_row(x, cur, 1) : (cur + cols < x->n ? cur + cols : cur);
  }
  else if (bk_keysym_is(e->keysym, "Up")) {
    to = cur < 0 ? 0 : x->ngroups > 0 ? step_row(x, cur, -1) : (cur - cols >= 0 ? cur - cols : cur);
  }
  else if (bk_keysym_is(e->keysym, awra_widget_rtl(w) ? "Left" : "Right") && cols > 1) {
    to = cur < 0 ? 0 : cur + 1; /* the next tile is on the left, right to left */
  }
  else if (bk_keysym_is(e->keysym, awra_widget_rtl(w) ? "Right" : "Left") && cols > 1) {
    to = cur < 0 ? 0 : cur - 1;
  }
  else if (bk_keysym_is(e->keysym, "Home")) {
    to = 0;
  }
  else if (bk_keysym_is(e->keysym, "End")) {
    to = x->n - 1;
  }
  else if (bk_keysym_is(e->keysym, "Page_Down") || bk_keysym_is(e->keysym, "Next")) {
    to = cur < 0 ? 0 : BK_MIN(x->n - 1, cur + page);
  }
  else if (bk_keysym_is(e->keysym, "Page_Up") || bk_keysym_is(e->keysym, "Prior")) {
    to = cur < 0 ? 0 : BK_MAX(0, cur - page);
  }
  else if ((bk_keysym_is(e->keysym, "Return") || bk_keysym_is(e->keysym, "KP_Enter")) && cur >= 0) {
    awra_emit_index(w, AWRA_SIGNAL_ACTIVATE, cur);
    return 1;
  }
  else if (bk_keysym_is(e->keysym, "space") && (mods & BK_CTRL) && cur >= 0) {
    ensure_sel(x);
    set_sel(x, cur, !x->sel[cur]);
    coll_emit_selection(w);
    return 1;
  }
  if (to == -2) {
    return 0;
  }
  const int was = focus_row(x);
  move_cursor(w, to, mods);
  /* 2: the focus stayed on its row (no ring shown for it, as GTK) */
  return x->cursor != was ? 1 : 2;
}

static void clear_groups(CollExt *x)
{
  for (int g = 0; g < x->ngroups; g++) {
    free(x->gtitle[g]);
  }
  free(x->gstart);
  free(x->gtitle);
  free(x->gy);
  x->gstart = NULL;
  x->gtitle = NULL;
  x->gy = NULL;
  x->ngroups = 0;
  x->group_h = 0;
}

static void coll_finalize(AwraWidget *w)
{
  CollExt *x = CX(w);
  for (int k = 0; k < x->nvis; k++) {
    free(x->vis[k].cells);
  }
  free(x->vis);
  for (int c = 0; c < x->ncols + 1 && x->pool; c++) {
    free(x->pool[c]);
    if (x->titles && x->titles[c]) {
      awra_text_layout_free(x->titles[c]);
    }
  }
  free(x->pool);
  free(x->npool);
  free(x->cappool);
  free(x->titles);
  for (int c = 0; c < x->ncols; c++) {
    free(x->cols[c].title);
  }
  free(x->cols);
  free(x->order);
  free(x->sel);
  free(x->band_initial);
  clear_groups(x);
  if (x->conceal_timer) {
    awra_source_remove(x->conceal_timer);
  }
  if (x->destroy) {
    x->destroy(x->data);
  }
}

/* GtkGridView / GtkColumnView: a grid whose bound cells are its cells
 * (only the items on screen, as GTK's), selected with their item, the
 * cursor's focused while the view has the focus */
static void coll_a11y(AwraWidget *w, AwraA11yInfo *info)
{
  CollExt *x = CX(w);
  info->role = AWRA_ACCESSIBLE_ROLE_GRID;
  info->selection = true;
  info->flags |= AWRA_A11Y_MULTISELECTABLE;
  (void)x;
}

/* the item a bound cell shows (-1: none) */
static int cell_index(CollExt *x, AwraWidget *child, int *r_col)
{
  for (int k = 0; k < x->nvis; k++) {
    for (int c = 0; c < (x->ncols > 0 ? x->ncols : 1); c++) {
      if (x->vis[k].cells && x->vis[k].cells[c] == child) {
        *r_col = c;
        return x->vis[k].index;
      }
    }
  }
  return -1;
}

static void coll_a11y_child(AwraWidget *w, AwraWidget *child, AwraA11yInfo *info)
{
  CollExt *x = CX(w);
  int col = 0;
  const int i = cell_index(x, child, &col);
  if (i < 0) {
    return;
  }
  info->role = AWRA_ACCESSIBLE_ROLE_GRID_CELL;
  awra_a11y_set_state(info, AWRA_ACCESSIBLE_STATE_SELECTED, i < x->sel_cap && x->sel[i]);
  info->flags |= AWRA_A11Y_FOCUSABLE;
  info->action = "activate";
  AwraWidget *win = awra_window_of(w);
  if (i == x->cursor && col == 0 && win && awra_window_focus(win) == w) {
    info->flags |= AWRA_A11Y_FOCUSED;
  }
}

static bool coll_a11y_child_do(AwraWidget *w, AwraWidget *child, int verb, double value)
{
  CollExt *x = CX(w);
  int col = 0;
  const int i = cell_index(x, child, &col);
  if (i < 0 || !awra_sensitive(w)) {
    return false;
  }
  switch (verb) {
    case AWRA_A11Y_DO_SELECT:
      awra_collection_view_set_selected(w, i, true);
      return true;
    case AWRA_A11Y_DO_DESELECT:
      awra_collection_view_set_selected(w, i, false);
      return true;
    case AWRA_A11Y_DO_ACTIVATE:
      awra_emit_index(w, AWRA_SIGNAL_ACTIVATE, i);
      return true;
    case AWRA_A11Y_DO_FOCUS:
      awra_collection_view_set_cursor(w, i);
      awra_widget_grab_focus(w);
      return true;
    case AWRA_A11Y_DO_SCROLL_TO:
      awra_collection_view_scroll_to(w, i);
      return true;
    default:
      return false;
  }
}

/* the rows show and take the pointer below the column headers, as
 * GtkColumnView's list view clips them: a row scrolled under a header is
 * cut at its bottom edge, never drawn over the titles */
static void coll_child_clip(AwraWidget *w, int *r_x, int *r_y, int *r_w, int *r_h)
{
  const CollExt *x = CX(w);
  *r_x = w->x;
  *r_y = w->y + x->header_h;
  *r_w = w->w;
  *r_h = BK_MAX(0, w->h - x->header_h);
}

static BKNode *coll_hit(BKNode *n, int x, int y)
{
  return awra_bk_hit(n, x, y);
}

static AwraClass coll_class = {
    .a11y = coll_a11y,
    .a11y_child = coll_a11y_child,
    .a11y_child_do = coll_a11y_child_do,
    .bk = AWRA_BK("AwraCollectionView", CLS_INTERACTIVE | CLS_CLIPS),
    .type = "AwraCollectionView",
    .flags = AWRA_CLASS_CONTAINER | AWRA_CLASS_CLIP | AWRA_CLASS_FOCUSABLE | AWRA_CLASS_EXPAND_ISOLATED,
    .ext_size = sizeof(CollExt),
    .finalize = coll_finalize,
    .measure = coll_measure,
    .allocate = coll_allocate,
    .draw = coll_draw,
    .draw_over = coll_draw_over,
    .press = coll_press,
    .drag = coll_drag,
    .release = coll_release,
    .motion = coll_motion,
    .key = coll_key,
    .scroll = coll_scroll,
    .cursor = coll_cursor,
    .child_clip = coll_child_clip,
};

/* ----------------------------------------------------------------------- */
/* Public API */

AwraWidget *awra_collection_view_new(AwraCollectionLayout layout)
{
  coll_class.bk.hit = coll_hit;
  AwraWidget *w = awra_widget_new(&coll_class);
  CollExt *x = CX(w);
  x->layout = layout;
  x->sort_col = -1;
  x->show_header = true;
  x->item_w = 108;
  x->item_h = 96;
  x->row_h = 30;
  x->max_cols = 7;
  x->cursor = -1;
  x->anchor = -1;
  x->hover = -1;
  x->drop = -1;
  x->header_hover = -1;
  x->resize_col = -1;
  ensure_pools(w);
  awra_widget_set_hexpand(w, true);
  awra_widget_set_vexpand(w, true);
  awra_signal_connect(w, AWRA_SIGNAL_LEAVE, coll_leave, NULL, NULL);
  return w;
}

void awra_collection_view_set_layout(AwraWidget *w, AwraCollectionLayout layout)
{
  CollExt *x = CX(w);
  if (x->layout == (int)layout) {
    return;
  }
  drop_pools(w);
  glide_stop(x);
  x->layout = layout;
  x->vvalue = 0;
  awra_widget_queue_resize(w);
  awra_invalidate(w);
}

AwraCollectionLayout awra_collection_view_layout(AwraWidget *w)
{
  return (AwraCollectionLayout)CX(w)->layout;
}

void awra_collection_view_set_factory(AwraWidget *w, AwraCollectionSetup setup,
                                      AwraCollectionBind bind, AwraCollectionUnbind unbind,
                                      void *data, AwraDestroyNotify destroy)
{
  CollExt *x = CX(w);
  drop_pools(w);
  if (x->destroy) {
    x->destroy(x->data);
  }
  x->setup = setup;
  x->bind = bind;
  x->unbind = unbind;
  x->data = data;
  x->destroy = destroy;
  awra_queue_allocate(w);
}

/* Other items came under a press or a marquee: what they held by index is
 * no longer theirs. */
static void forget_press(CollExt *x)
{
  if (x->press_index >= 0) {
    x->press_index = -2; /* consumed: it must not carry another item */
  }
  free(x->band_initial);
  x->band_initial = NULL;
}

void awra_collection_view_set_item_count(AwraWidget *w, int n)
{
  CollExt *x = CX(w);
  forget_press(x);
  unbind_all(w);
  glide_stop(x);
  x->n = BK_MAX(0, n);
  /* other items: their groups are set again */
  clear_groups(x);
  const bool had_selection = x->sel_count > 0;
  clear_sel(x);
  ensure_sel(x);
  x->cursor = -1;
  x->anchor = -1;
  x->hover = -1;
  x->drop = -1;
  x->vvalue = 0;
  awra_widget_queue_resize(w);
  awra_queue_allocate(w);
  awra_invalidate(w);
  if (had_selection) {
    coll_emit_selection(w);
  }
}

void awra_collection_view_set_groups(AwraWidget *w, const int *starts, const char *const *titles, int n)
{
  CollExt *x = CX(w);
  clear_groups(x);
  if (n > 0 && starts) {
    x->gstart = (int *)malloc(sizeof(int) * (size_t)n);
    x->gtitle = (char **)calloc((size_t)n, sizeof(char *));
    x->gy = (int *)calloc((size_t)n, sizeof(int));
    if (!x->gstart || !x->gtitle || !x->gy) {
      free(x->gstart);
      free(x->gtitle);
      free(x->gy);
      x->gstart = NULL;
      x->gtitle = NULL;
      x->gy = NULL;
    }
    else {
      for (int g = 0; g < n; g++) {
        x->gstart[g] = starts[g];
        x->gtitle[g] = awra_strdup(titles && titles[g] ? titles[g] : "");
      }
      x->ngroups = n;
    }
  }
  /* the items move: laid out again, the scroll kept within */
  compute_geometry(w);
  awra_queue_allocate(w);
  awra_invalidate(w);
}

int awra_collection_view_group_count(AwraWidget *w)
{
  return CX(w)->ngroups;
}

int awra_collection_view_item_count(AwraWidget *w)
{
  return CX(w)->n;
}

void awra_collection_view_items_changed(AwraWidget *w, int position, int removed, int added)
{
  CollExt *x = CX(w);
  position = BK_CLAMP(position, 0, x->n);
  removed = BK_CLAMP(removed, 0, x->n - position);
  added = BK_MAX(0, added);
  forget_press(x);
  unbind_all(w);
  const int nn = x->n - removed + added;
  /* the selection follows the items that stay */
  ensure_sel(x);
  uint8_t *ns = (uint8_t *)calloc((size_t)BK_MAX(64, nn), 1);
  int count = 0;
  for (int i = 0; i < x->n; i++) {
    int j = i < position ? i : i < position + removed ? -1 : i - removed + added;
    if (j >= 0 && x->sel[i]) {
      ns[j] = 1;
      count++;
    }
  }
  const bool changed = count != x->sel_count;
  free(x->sel);
  x->sel = ns;
  x->sel_cap = BK_MAX(64, nn);
  x->sel_count = count;
  const int shift = added - removed;
  if (x->cursor >= position + removed) {
    x->cursor += shift;
  }
  else if (x->cursor >= position) {
    x->cursor = BK_MIN(position, nn - 1);
  }
  if (x->anchor >= position) {
    x->anchor = BK_CLAMP(x->anchor + shift, -1, nn - 1);
  }
  x->n = nn;
  x->hover = -1;
  x->drop = -1;
  awra_queue_allocate(w);
  awra_invalidate(w);
  if (changed) {
    coll_emit_selection(w);
  }
}

void awra_collection_view_rebind(AwraWidget *w, int index)
{
  CollExt *x = CX(w);
  for (int k = 0; k < x->nvis; k++) {
    Bound *b = &x->vis[k];
    if (b->cells && (index < 0 || b->index == index)) {
      const int i = b->index;
      unbind_one(w, b);
      bind_one(w, b, i);
      place_cells(w, b);
    }
  }
  awra_invalidate(w);
}

AwraWidget *awra_collection_view_cell(AwraWidget *w, int index, int column)
{
  CollExt *x = CX(w);
  if (index < x->first || index >= x->first + x->nvis) {
    return NULL;
  }
  Bound *b = &x->vis[index - x->first];
  if (!b->cells) {
    return NULL;
  }
  const int c = x->layout == AWRA_COLLECTION_GRID ? 0 : column;
  return c >= 0 && c < ncells(x) ? b->cells[c] : NULL;
}

void awra_collection_view_visible_range(AwraWidget *w, int *r_first, int *r_count)
{
  CollExt *x = CX(w);
  if (r_first) {
    *r_first = x->first;
  }
  if (r_count) {
    *r_count = x->nvis;
  }
}

void awra_collection_view_set_item_size(AwraWidget *w, int width, int height)
{
  CollExt *x = CX(w);
  if (x->item_w == width && x->item_h == height) {
    return;
  }
  x->item_w = width;
  x->item_h = height;
  awra_widget_queue_resize(w);
  awra_queue_allocate(w);
  awra_invalidate(w);
}

void awra_collection_view_set_row_height(AwraWidget *w, int height)
{
  CollExt *x = CX(w);
  if (x->row_h == height) {
    return;
  }
  /* keep the first visible row in place */
  const double ratio = x->tile_h > 0 ? x->vvalue / x->tile_h : 0;
  x->row_h = height;
  if (x->layout == AWRA_COLLECTION_LIST) {
    x->vvalue = ratio * (list_row_h(x) + awra_px(x->row_gap));
  }
  awra_queue_allocate(w);
  awra_invalidate(w);
}

void awra_collection_view_set_row_spacing(AwraWidget *w, int spacing)
{
  CollExt *x = CX(w);
  spacing = BK_MAX(0, spacing);
  if (x->row_gap == spacing) {
    return;
  }
  const double ratio = x->tile_h > 0 ? x->vvalue / x->tile_h : 0;
  x->row_gap = spacing;
  if (x->layout == AWRA_COLLECTION_LIST) {
    x->vvalue = ratio * (list_row_h(x) + awra_px(x->row_gap));
  }
  awra_queue_allocate(w);
  awra_invalidate(w);
}

void awra_collection_view_set_side_inset(AwraWidget *w, int inset)
{
  CollExt *x = CX(w);
  inset = BK_MAX(0, inset);
  if (x->inset == inset) {
    return;
  }
  x->inset = inset;
  awra_queue_allocate(w);
  awra_invalidate(w);
}

void awra_collection_view_set_lead_inset(AwraWidget *w, int extra)
{
  CollExt *x = CX(w);
  extra = BK_MAX(0, extra);
  if (x->lead == extra) {
    return;
  }
  x->lead = extra;
  awra_queue_allocate(w);
  awra_invalidate(w);
}

void awra_collection_view_set_whole_rows(AwraWidget *w, bool whole)
{
  CX(w)->whole_rows = whole;
}

void awra_collection_view_set_max_columns(AwraWidget *w, int n)
{
  CX(w)->max_cols = n;
  awra_queue_allocate(w);
}

int awra_collection_view_add_column(AwraWidget *w, const char *title, int width, bool expand)
{
  CollExt *x = CX(w);
  drop_pools(w);
  x->cols = (Column *)realloc(x->cols, sizeof(Column) * (size_t)(x->ncols + 1));
  x->order = (int *)realloc(x->order, sizeof(int) * (size_t)(x->ncols + 1));
  x->order[x->ncols] = x->ncols;
  Column *c = &x->cols[x->ncols];
  memset(c, 0, sizeof(*c));
  c->title = awra_strdup(title ? title : "");
  c->width = width;
  c->expand = expand;
  c->visible = true;
  c->resizable = true;
  x->ncols++;
  ensure_pools(w);
  awra_widget_queue_resize(w);
  awra_queue_allocate(w);
  return x->ncols - 1;
}

void awra_collection_view_set_column_title(AwraWidget *w, int column, const char *title)
{
  CollExt *x = CX(w);
  if (column < 0 || column >= x->ncols) {
    return;
  }
  awra_set_str(&x->cols[column].title, title ? title : "");
  awra_invalidate(w);
}

void awra_collection_view_set_column_visible(AwraWidget *w, int column, bool visible)
{
  CollExt *x = CX(w);
  if (column < 0 || column >= x->ncols || x->cols[column].visible == visible) {
    return;
  }
  x->cols[column].visible = visible;
  /* rows get (or lose) that cell */
  unbind_all(w);
  awra_queue_allocate(w);
  awra_invalidate(w);
}

bool awra_collection_view_column_visible(AwraWidget *w, int column)
{
  CollExt *x = CX(w);
  return column >= 0 && column < x->ncols && x->cols[column].visible;
}

void awra_collection_view_set_column_width(AwraWidget *w, int column, int width)
{
  CollExt *x = CX(w);
  if (column < 0 || column >= x->ncols) {
    return;
  }
  x->cols[column].width = width;
  awra_queue_allocate(w);
  awra_invalidate(w);
}

int awra_collection_view_column_width(AwraWidget *w, int column)
{
  CollExt *x = CX(w);
  if (column < 0 || column >= x->ncols) {
    return 0;
  }
  return (int)floorf(x->cols[column].w / awra_scale() + 0.5f);
}

void awra_collection_view_set_columns_reorderable(AwraWidget *w, bool reorderable)
{
  CX(w)->reorderable = reorderable;
}

void awra_collection_view_set_column_order(AwraWidget *w, const int *order, int n)
{
  CollExt *x = CX(w);
  if (x->ncols == 0) {
    return;
  }
  uint8_t *seen = (uint8_t *)calloc((size_t)x->ncols, 1);
  if (!seen) {
    return;
  }
  int k = 0;
  for (int i = 0; i < n && order; i++) {
    const int c = order[i];
    if (c >= 0 && c < x->ncols && !seen[c]) {
      seen[c] = 1;
      x->order[k++] = c;
    }
  }
  /* the columns it leaves out follow in their own order */
  for (int c = 0; c < x->ncols; c++) {
    if (!seen[c]) {
      x->order[k++] = c;
    }
  }
  free(seen);
  awra_queue_allocate(w);
  awra_invalidate(w);
}

int awra_collection_view_get_column_order(AwraWidget *w, int *out, int max)
{
  CollExt *x = CX(w);
  for (int k = 0; k < x->ncols && k < max && out; k++) {
    out[k] = x->order[k];
  }
  return x->ncols;
}

void awra_collection_view_set_sort_column(AwraWidget *w, int column, bool descending)
{
  CollExt *x = CX(w);
  x->sort_col = column;
  x->sort_desc = descending;
  awra_invalidate(w);
}

void awra_collection_view_set_sort_indicator_visible(AwraWidget *w, bool visible)
{
  CollExt *x = CX(w);
  if (x->sort_hidden == !visible) {
    return;
  }
  x->sort_hidden = !visible;
  awra_widget_queue_resize(w);
  awra_invalidate(w);
}

void awra_collection_view_set_show_header(AwraWidget *w, bool show)
{
  CX(w)->show_header = show;
  awra_widget_queue_resize(w);
  awra_queue_allocate(w);
}

void awra_collection_view_set_band_style(AwraWidget *w, bool accent, double fill_alpha,
                                         double border_alpha, int radius, bool fade)
{
  CollExt *x = CX(w);
  x->band_styled = true;
  x->band_accent = accent;
  x->band_fill = (float)fill_alpha;
  x->band_border = (float)border_alpha;
  x->band_radius = (float)radius;
  x->band_fade = fade;
  awra_invalidate(w);
}

int awra_collection_view_header_height(AwraWidget *w)
{
  return (int)floorf(compute_header_h(CX(w)) / awra_scale() + 0.5f);
}

int awra_collection_view_column_at(AwraWidget *w, double x, double y)
{
  return header_column_at(w, w->x + awra_px(x), w->y + awra_px(y), NULL);
}

int awra_collection_view_index_at(AwraWidget *w, double x, double y, bool *r_on_content)
{
  bool content = false;
  const int i = index_at(w, w->x + awra_px(x), w->y + awra_px(y), &content);
  if (r_on_content) {
    *r_on_content = content;
  }
  return i;
}

bool awra_collection_view_item_bounds(AwraWidget *w, int index, double *r_x, double *r_y,
                                      double *r_w, double *r_h)
{
  CollExt *x = CX(w);
  if (index < 0 || index >= x->n) {
    return false;
  }
  int rx, ry, rw, rh;
  item_rect(w, index, &rx, &ry, &rw, &rh);
  const float s = awra_scale();
  *r_x = (rx - w->x) / s;
  *r_y = (ry - w->y) / s;
  *r_w = rw / s;
  *r_h = rh / s;
  return true;
}

bool awra_collection_view_is_selected(AwraWidget *w, int index)
{
  CollExt *x = CX(w);
  return index >= 0 && index < x->n && index < x->sel_cap && x->sel[index];
}

int awra_collection_view_selected_count(AwraWidget *w)
{
  return CX(w)->sel_count;
}

int awra_collection_view_get_selected(AwraWidget *w, int *out, int max)
{
  CollExt *x = CX(w);
  int k = 0;
  for (int i = 0; i < x->n && i < x->sel_cap && (max < 0 || k < max); i++) {
    if (x->sel[i]) {
      if (out) {
        out[k] = i;
      }
      k++;
    }
  }
  return k;
}

void awra_collection_view_set_selected(AwraWidget *w, int index, bool selected)
{
  CollExt *x = CX(w);
  if (index < 0 || index >= x->n) {
    return;
  }
  ensure_sel(x);
  if ((bool)x->sel[index] == selected) {
    return;
  }
  set_sel(x, index, selected);
  coll_emit_selection(w);
}

void awra_collection_view_select_only(AwraWidget *w, const int *indices, int n)
{
  CollExt *x = CX(w);
  clear_sel(x);
  ensure_sel(x);
  for (int k = 0; k < n; k++) {
    set_sel(x, indices[k], true);
  }
  if (n > 0 && indices[0] >= 0 && indices[0] < x->n) {
    x->cursor = indices[0];
    x->anchor = indices[0];
  }
  coll_emit_selection(w);
}

void awra_collection_view_select_all(AwraWidget *w)
{
  CollExt *x = CX(w);
  ensure_sel(x);
  for (int i = 0; i < x->n; i++) {
    x->sel[i] = 1;
  }
  x->sel_count = x->n;
  coll_emit_selection(w);
}

void awra_collection_view_unselect_all(AwraWidget *w)
{
  CollExt *x = CX(w);
  if (x->sel_count == 0) {
    return;
  }
  clear_sel(x);
  coll_emit_selection(w);
}

int awra_collection_view_cursor(AwraWidget *w)
{
  return CX(w)->cursor;
}

void awra_collection_view_set_cursor(AwraWidget *w, int index)
{
  CollExt *x = CX(w);
  x->cursor = index >= 0 && index < x->n ? index : -1;
  x->anchor = x->cursor;
  awra_invalidate(w);
}

void awra_collection_view_scroll_to(AwraWidget *w, int index)
{
  /* the items may have changed since the last layout: where this one is, and
   * how far the view scrolls, are read for those there now */
  compute_geometry(w);
  reveal_index(w, index);
}

/* GtkListBase's anchor (gtk_list_base_adjustment_value_changed_cb): the
 * item at the point of the view the scroll position says (the top when at
 * the top, the bottom at the bottom, in proportion between), and which of
 * its edges keeps its place there */
int awra_collection_view_get_anchor(AwraWidget *w, double *r_align, bool *r_end)
{
  CollExt *x = CX(w);
  *r_align = 0.0;
  *r_end = false;
  if (x->n <= 0 || x->tile_h <= 0 || x->view_h <= 0) {
    return -1;
  }
  const double total = BK_MAX(x->content_h, x->view_h), page = x->view_h, value = x->vvalue;
  const double align = total == page ? 0.5 : value / (total - page);
  double along = value + floor(align * page + 0.5);
  along = fmin(fmax(along, 0.0), total - 1.0);
  const int first = row_first(x, BK_MIN(first_item_from(x, along), x->n - 1));
  const double top = item_top(x, first), bottom = top + x->tile_h;
  bool end;
  if (top < value && bottom <= value + page) {
    end = true;
  }
  else if (top >= value && bottom > value + page) {
    end = false;
  }
  else {
    end = top + x->tile_h / 2 > along;
  }
  *r_end = end;
  *r_align = ((end ? bottom : top) - value) / page;
  return first;
}

int awra_collection_view_get_anchor_at(AwraWidget *w, double y, double *r_align)
{
  CollExt *x = CX(w);
  *r_align = 0.0;
  if (x->n <= 0 || x->tile_h <= 0 || x->view_h <= 0) {
    return -1;
  }
  const double at = fmin(fmax(y * awra_scale() - x->header_h, 0.0), (double)x->view_h);
  const int i = BK_MIN(first_item_from(x, x->vvalue + at), x->n - 1);
  *r_align = (item_top(x, i) - x->vvalue) / x->view_h;
  return i;
}

void awra_collection_view_set_anchor(AwraWidget *w, int index, double align, bool end)
{
  CollExt *x = CX(w);
  compute_geometry(w); /* the items or their size may have changed */
  if (index < 0 || index >= x->n || x->tile_h <= 0) {
    return;
  }
  const double top = item_top(x, index);
  const double v = (end ? top + x->tile_h : top) - align * x->view_h;
  const double maxv = BK_MAX(0, x->content_h - x->view_h);
  const double nv = v < 0 ? 0 : v > maxv ? maxv : v;
  glide_stop(x);
  if (nv != x->vvalue) {
    x->vvalue = nv;
    show_bar(w);
  }
  awra_queue_allocate(w);
  awra_invalidate(w);
}

double awra_collection_view_vvalue(AwraWidget *w)
{
  return CX(w)->vvalue / awra_scale();
}

void awra_collection_view_set_vvalue(AwraWidget *w, double value)
{
  CollExt *x = CX(w);
  const double v = value * awra_scale();
  glide_stop(x);
  if (v != x->vvalue) {
    x->vvalue = v;
    show_bar(w);
  }
  awra_queue_allocate(w);
  awra_invalidate(w);
}

void awra_collection_view_set_drop_index(AwraWidget *w, int index)
{
  CollExt *x = CX(w);
  if (x->drop == index) {
    return;
  }
  x->drop = index;
  awra_invalidate(w);
}

int awra_collection_view_grid_columns(AwraWidget *w)
{
  return CX(w)->grid_cols;
}
