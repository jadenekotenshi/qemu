/*
 * What a program with a Motif or Xt event loop drew into the front buffer,
 * shown when it goes back to that loop.
 *
 * On the board the front buffer is the screen. Here somebody has to say that
 * a picture is ready, and a program that waits for events in IRIS GL (qread),
 * swaps or flushes does. One that has its windows from GLXlink and its events
 * from Xlib may do none of it: Showcase's palette turns frontbuffer on once
 * and then only draws. So before such drawing the library sends the window an
 * event of its own, over the program's connection. The request leaves Xlib's
 * buffer when the program waits, the event comes back at once, and Xlib shows
 * it to wake_event before the program could see it.
 */
#include <X11/Xlibint.h>
#include <X11/Xproto.h>
#include "irisgl_shim.h"

static Display *wake_dpy;
static Atom wake_atom;
static int wake_sent;
static Bool (*wake_before)(Display *, XEvent *, xEvent *);

static Bool
wake_event(Display *d, XEvent *e, xEvent *w)
{
	Display *was;

	if (w->u.clientMessage.u.l.type != wake_atom)
		return (*wake_before)(d, e, w);
	wake_sent = 0;
	/* Xlib is in the middle of reading from the program's connection, so
	 * what the present asks of the server goes over the library's own. */
	was = hgl_iris.gldpy;
	hgl_iris.gldpy = hgl_display();
	hgl_iris_present_if_single();
	hgl_iris.gldpy = was;
	return False;	/* not for the program */
}

/* The current window, linked with GLXlink, is about to be drawn into. */
void
hgl_wake(void)
{
	Display *d = hgl_iris.gldpy;
	XEvent e;

	if (wake_sent || !hgl_iris.glx || d == NULL || d == hgl_display() ||
	    (hgl_iris.want_double && !hgl_iris.front))
		return;
	if (wake_dpy == NULL) {
		wake_dpy = d;
		wake_atom = XInternAtom(d, "_HGL_WAKE", False);
		wake_before = XESetWireToEvent(d, ClientMessage, wake_event);
	}
	if (d != wake_dpy)
		return;
	e.xclient.type = ClientMessage;
	e.xclient.window = hgl_iris.win;
	e.xclient.message_type = wake_atom;
	e.xclient.format = 32;
	e.xclient.data.l[0] = 0;
	/* No event mask: to the client that made the window, the program. */
	XSendEvent(d, hgl_iris.win, False, NoEventMask, &e);
	wake_sent = 1;
}
