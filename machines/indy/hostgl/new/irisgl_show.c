/*
 * What a single-buffered window has so far, shown while the program goes on.
 *
 * On the board such drawing is on the screen at once. Here a picture is shown
 * when the program flushes or reads the queue. mandel does neither: it writes
 * row after row, and then waits in select. So a picture is also shown
 *
 *  - before new drawing, when the last one is a tenth of a second old (or
 *    more, when a show takes long: flight's, with its big overlay), and
 *  - when the program itself (not a library, such as Xlib) waits in select,
 *    poll, sginap or sleep: irisgl_wait.s puts those calls through hgl_waiting.
 */
#include <sys/types.h>
#include <sys/time.h>
#include "irisgl_shim.h"

int hgl_drawn;
static long shown_ms, every_ms = 100;

static long
now_ms(void)
{
	struct timeval t;

	gettimeofday(&t, NULL);
	return (long)((unsigned long)t.tv_sec * 1000 + t.tv_usec / 1000);
}

static int
single(void)
{
	return !hgl_iris.want_double || hgl_iris.front;
}

void
hgl_shown(void)
{
	hgl_drawn = 0;
	if (single())
		shown_ms = now_ms();
}

void
hgl_show_due(void)
{
	static long asked_ms;
	static int skip, n;
	long now;

	if (hgl_compiling)
		return;
	if (hgl_drawn && single() && ++n > skip) {
		n = 0;
		now = now_ms();
		/* The time is a system call: ask less often while the drawing
		 * calls come fast. */
		skip = now - asked_ms < 2 ? (skip < 64 ? skip * 2 + 1 : skip) : 0;
		asked_ms = now;
		if (now - shown_ms >= every_ms || now < shown_ms) {
			hgl_iris_present_if_single();
			shown_ms = now_ms();
			every_ms = (shown_ms - now) * 10;
			every_ms = every_ms < 100 ? 100 : every_ms > 2000 ? 2000 : every_ms;
		}
	}
	hgl_drawn = 1;
}

void
hgl_waiting(unsigned long from)
{
	/* A program's own code is at the bottom of its memory, and the shared
	 * libraries are far above it. */
	if (hgl_drawn && !hgl_compiling && from < 0x0c000000UL)
		hgl_iris_present_if_single();
}

/*
 * The pointer's events come only while it is over the program's window, but
 * MOUSEX and MOUSEY are its place on the screen, always: blast reads them
 * once at the start. Asked again after 4 ms at the earliest, so that both
 * are from one answer.
 */
void
hgl_pointer(void)
{
	static long asked_ms;
	long now = now_ms();
	Display *d = hgl_display();
	Window r, c;
	int x, y, wx, wy;
	unsigned m;

	if (now - asked_ms < 4 && now >= asked_ms)
		return;
	asked_ms = now;
	if (XQueryPointer(d, DefaultRootWindow(d), &r, &c, &x, &y, &wx, &wy, &m)) {
		hgl_iris.mousex = x;
		hgl_iris.mousey = HeightOfScreen(DefaultScreenOfDisplay(d)) - 1 - y;
	}
}
