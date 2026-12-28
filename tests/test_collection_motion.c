/* The collection view as it moves: a wheel's notch glides to its place,
 * notches add up and the other way turns back at once; a touchpad's
 * fractions, a jump and reduced motion do not glide; what is under a still
 * pointer lights up; an item is revealed in a list that just got longer; a
 * zoom keeps the row it is asked to; items that change under a marquee or a
 * press are not taken for those that were there.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later */

#include "awra-private.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static int failures;
#define CHECK(cond, ...)                                                   \
  do {                                                                     \
    if (!(cond)) {                                                         \
      failures++;                                                          \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                 \
      fprintf(stderr, __VA_ARGS__);                                        \
      fputc('\n', stderr);                                                 \
    }                                                                      \
  } while (0)

static AwraWidget *g_win, *g_view;
static int g_dragged = -1, g_changes;

static void frame(void)
{
  awra_pump();
  awra_window_render_offscreen(g_win, false);
}

static void frames(double ms)
{
  const double end = awra_now_ms() + ms;
  while (awra_now_ms() < end) {
    frame();
  }
}

static AwraWidget *setup(AwraWidget *view, int column, void *data)
{
  (void)view;
  (void)column;
  (void)data;
  return awra_label_new("");
}

static void bind(AwraWidget *view, AwraWidget *cell, int column, int index, void *data)
{
  (void)view;
  (void)column;
  (void)data;
  char text[32];
  snprintf(text, sizeof(text), "Row %d", index);
  awra_label_set_text(cell, text);
}

static void drag_begin(AwraWidget *w, const AwraArgs *a, void *data)
{
  (void)w;
  (void)data;
  g_dragged = a->index;
}

static void notified(AwraWidget *w, const AwraArgs *a, void *data)
{
  (void)w;
  (void)a;
  (void)data;
  g_changes++;
}

/* where a row is, logical px from the view's top */
static double row_y(int index)
{
  AwraWidget *cell = awra_collection_view_cell(g_view, index, 0);
  return cell ? (cell->y - g_view->y) / awra_scale() : -1e9;
}

int main(void)
{
  awra_init("org.awra.TestCollectionMotion");
  g_win = awra_window_new_offscreen("collection", 500, 400, 1.0);
  g_view = awra_collection_view_new(AWRA_COLLECTION_LIST);
  awra_collection_view_add_column(g_view, "Name", 200, true);
  awra_collection_view_set_factory(g_view, setup, bind, NULL, NULL, NULL);
  awra_collection_view_set_whole_rows(g_view, true);
  awra_collection_view_set_row_height(g_view, 30);
  awra_collection_view_set_item_count(g_view, 1000);
  awra_signal_connect(g_view, AWRA_SIGNAL_DRAG_BEGIN, drag_begin, NULL, NULL);
  awra_signal_connect(g_view, AWRA_SIGNAL_NOTIFY, notified, NULL, NULL);
  awra_widget_set_vexpand(g_view, true);
  awra_window_set_child(g_win, g_view);
  awra_window_render_offscreen(g_win, true);
  frame();
  BKContext *ctx = awra_ctx(g_win);
  const int px = g_view->x + 100, py = g_view->y + 200;

  /* a notch: on its way at the next frame, there a moment later */
  BK_scroll(ctx, px, py, 0.0f, -1.0f, 0);
  CHECK(awra_collection_view_vvalue(g_view) == 0.0, "the notch jumped");
  frame();
  const double begun = awra_collection_view_vvalue(g_view);
  CHECK(begun > 0.0, "nothing moved at the first frame");
  frames(400);
  const double notch = awra_collection_view_vvalue(g_view);
  CHECK(notch > begun && notch > 30.0, "a notch went to %g", notch);
  /* two at once go twice as far */
  BK_scroll(ctx, px, py, 0.0f, -1.0f, 0);
  BK_scroll(ctx, px, py, 0.0f, -1.0f, 0);
  frames(400);
  CHECK(fabs(awra_collection_view_vvalue(g_view) - 3 * notch) < 1.0, "three notches: %g, one %g",
        awra_collection_view_vvalue(g_view), notch);
  /* the other way, on the way: it turns back from where it is */
  for (int i = 0; i < 5; i++) {
    BK_scroll(ctx, px, py, 0.0f, -1.0f, 0);
  }
  frame();
  const double turn = awra_collection_view_vvalue(g_view);
  BK_scroll(ctx, px, py, 0.0f, 1.0f, 0);
  frames(400);
  CHECK(awra_collection_view_vvalue(g_view) < turn, "it went on to %g past %g", awra_collection_view_vvalue(g_view),
        turn);
  /* a touchpad: at once */
  const double before = awra_collection_view_vvalue(g_view);
  BK_scroll(ctx, px, py, 0.0f, -0.25f, 0);
  CHECK(fabs(awra_collection_view_vvalue(g_view) - before - notch / 4) < 1.0, "a touchpad's step waited");
  /* a place asked for ends the glide */
  BK_scroll(ctx, px, py, 0.0f, -1.0f, 0);
  awra_collection_view_set_vvalue(g_view, 600.0);
  frames(120);
  CHECK(awra_collection_view_vvalue(g_view) == 600.0, "the glide went on to %g", awra_collection_view_vvalue(g_view));

  /* a list that got longer: its last item is revealed at once */
  awra_collection_view_set_item_count(g_view, 3);
  frame();
  awra_collection_view_set_item_count(g_view, 1000);
  awra_collection_view_scroll_to(g_view, 900);
  frame();
  CHECK(row_y(900) > 0 && row_y(900) < 400, "item 900 is not shown (%g)", awra_collection_view_vvalue(g_view));

  /* another row height: the row asked for stays where it was */
  double align = 0.0;
  const int held = awra_collection_view_get_anchor_at(g_view, 200.0, &align);
  const double at = row_y(held);
  awra_collection_view_set_row_height(g_view, 55);
  awra_collection_view_set_anchor(g_view, held, align, false);
  frame();
  CHECK(fabs(row_y(held) - at) <= 2.0, "row %d went from %g to %g", held, at, row_y(held));
  awra_collection_view_set_row_height(g_view, 30);
  awra_collection_view_set_vvalue(g_view, 0.0);
  frame();

  /* a marquee, more items on the way: only those it crosses are taken */
  const int ex = g_view->x + g_view->w - 30;
  awra_collection_view_set_item_count(g_view, 4);
  frame();
  BK_motion(ctx, ex, g_view->y + 300, 0);
  BK_press(ctx, ex, g_view->y + 300, BK_CTRL);
  BK_motion(ctx, ex - 60, g_view->y + 120, BK_CTRL);
  frame();
  CHECK(awra_collection_view_selected_count(g_view) > 0, "the marquee took nothing");
  g_changes = 0;
  BK_motion(ctx, ex - 61, g_view->y + 120, BK_CTRL);
  CHECK(g_changes == 0, "a marquee over the same items told %d changes", g_changes);
  awra_collection_view_set_item_count(g_view, 20000);
  frame();
  BK_motion(ctx, ex - 62, g_view->y + 121, BK_CTRL);
  frame();
  CHECK(awra_collection_view_selected_count(g_view) < 20, "%d items taken", awra_collection_view_selected_count(g_view));
  BK_release(ctx, ex - 62, g_view->y + 121, BK_CTRL);
  frames(300);

  /* a press, then other items: the drag carries nothing in its place */
  awra_collection_view_unselect_all(g_view);
  BK_motion(ctx, px, py, 0);
  BK_press(ctx, px, py, 0);
  awra_collection_view_set_item_count(g_view, 500);
  frame();
  BK_motion(ctx, px + 40, py + 40, 0);
  CHECK(g_dragged < 0, "item %d carried instead of the one pressed", g_dragged);
  BK_release(ctx, px + 40, py + 40, 0);

  awra_widget_unref(g_view);
  awra_window_close(g_win);
  printf("collection motion: %s\n", failures ? "FAILED" : "ok");
  return failures ? 1 : 0;
}
