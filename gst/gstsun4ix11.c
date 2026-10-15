/*
 * gstsun4ix11.c — X11 helper for sun4iximagesink
 *
 * Manages X11 window creation, external window support, and an event
 * thread that caches window geometry so show_frame needs no Xlib calls.
 */

#include <string.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>

#include <gst/video/videooverlay.h>

#include "gstsun4ix11.h"
#include "gstsun4idrm.h"

GST_DEBUG_CATEGORY_EXTERN (sun4i_ximagesink_debug);
#define GST_CAT_DEFAULT sun4i_ximagesink_debug

/* --- Open / Close --- */

gboolean
sun4i_x11_open (GstSun4iXImageSink *self)
{
  self->xdisplay = XOpenDisplay (self->display_name);
  if (!self->xdisplay) {
    GST_ERROR_OBJECT (self, "Failed to open X display '%s'",
        self->display_name ? self->display_name : "(default)");
    return FALSE;
  }

  self->screen_width = DisplayWidth (self->xdisplay,
      DefaultScreen (self->xdisplay));
  self->screen_height = DisplayHeight (self->xdisplay,
      DefaultScreen (self->xdisplay));

  GST_INFO_OBJECT (self, "X11 display opened: %s, screen %dx%d",
      DisplayString (self->xdisplay),
      self->screen_width, self->screen_height);

  return TRUE;
}

void
sun4i_x11_close (GstSun4iXImageSink *self)
{
  /* Stop event thread first */
  if (self->event_thread) {
    self->event_thread_run = FALSE;
    g_thread_join (self->event_thread);
    self->event_thread = NULL;
  }

  if (self->xdisplay) {
    if (self->xwindow && !self->xwindow_external) {
      XDestroyWindow (self->xdisplay, self->xwindow);
    }
    self->xwindow = 0;
    XCloseDisplay (self->xdisplay);
    self->xdisplay = NULL;
  }

  self->xwindow_external = FALSE;
}

/* --- Window creation --- */

gboolean
sun4i_x11_create_window (GstSun4iXImageSink *self, gint width, gint height)
{
  Window root;
  XSetWindowAttributes attr;
  Atom wm_delete;

  if (!self->xdisplay)
    return FALSE;

  root = DefaultRootWindow (self->xdisplay);

  attr.background_pixel = BlackPixel (self->xdisplay,
      DefaultScreen (self->xdisplay));
  attr.event_mask = StructureNotifyMask | VisibilityChangeMask |
      ExposureMask;

  self->xwindow = XCreateWindow (self->xdisplay, root,
      0, 0, width, height, 0,
      CopyFromParent, InputOutput, CopyFromParent,
      CWBackPixel | CWEventMask, &attr);

  if (!self->xwindow) {
    GST_ERROR_OBJECT (self, "Failed to create X11 window");
    return FALSE;
  }

  /* Set window title */
  XStoreName (self->xdisplay, self->xwindow, "sun4iximagesink");

  /* Handle WM_DELETE_WINDOW to send EOS instead of crashing */
  wm_delete = XInternAtom (self->xdisplay, "WM_DELETE_WINDOW", False);
  XSetWMProtocols (self->xdisplay, self->xwindow, &wm_delete, 1);

  XMapWindow (self->xdisplay, self->xwindow);
  XSync (self->xdisplay, False);

  /* Initialize cached geometry */
  g_mutex_lock (&self->win_lock);
  self->win_x = 0;
  self->win_y = 0;
  self->win_w = width;
  self->win_h = height;
  self->win_visible = TRUE;
  g_mutex_unlock (&self->win_lock);

  self->xwindow_external = FALSE;

  GST_INFO_OBJECT (self, "Created X11 window 0x%lx (%dx%d)",
      self->xwindow, width, height);

  return TRUE;
}

void
sun4i_x11_set_window_handle (GstSun4iXImageSink *self, guintptr xid)
{
  GST_DEBUG_OBJECT (self, "Using external window 0x%lx", (gulong) xid);

  /* If we already created our own window, destroy it */
  if (self->xwindow && !self->xwindow_external && self->xdisplay) {
    XDestroyWindow (self->xdisplay, self->xwindow);
  }

  self->xwindow = (Window) xid;
  self->xwindow_external = TRUE;

  /* Select events on external window */
  if (self->xdisplay && self->xwindow) {
    XSelectInput (self->xdisplay, self->xwindow,
        StructureNotifyMask | VisibilityChangeMask | ExposureMask);
    XSync (self->xdisplay, False);

    /* Get initial geometry */
    {
      XWindowAttributes wattr;
      Window child;
      gint abs_x, abs_y;

      if (XGetWindowAttributes (self->xdisplay, self->xwindow, &wattr)) {
        XTranslateCoordinates (self->xdisplay, self->xwindow,
            DefaultRootWindow (self->xdisplay), 0, 0, &abs_x, &abs_y, &child);

        g_mutex_lock (&self->win_lock);
        self->win_x = abs_x;
        self->win_y = abs_y;
        self->win_w = wattr.width;
        self->win_h = wattr.height;
        self->win_visible = (wattr.map_state == IsViewable);
        g_mutex_unlock (&self->win_lock);
      }
    }
  }
}

/* --- Event thread --- */

/*
 * Check if window has _NET_WM_STATE_HIDDEN (minimized).
 */
static gboolean
check_window_hidden (Display *dpy, Window win)
{
  Atom actual_type;
  int actual_format;
  unsigned long nitems, bytes_after;
  unsigned char *data = NULL;
  Atom hidden_atom = XInternAtom (dpy, "_NET_WM_STATE_HIDDEN", True);
  Atom state_atom = XInternAtom (dpy, "_NET_WM_STATE", True);
  gboolean is_hidden = FALSE;

  if (hidden_atom == None || state_atom == None)
    return FALSE;

  if (XGetWindowProperty (dpy, win, state_atom, 0, 1024, False,
          XA_ATOM, &actual_type, &actual_format, &nitems, &bytes_after,
          &data) == Success && data) {
    Atom *atoms = (Atom *) data;
    for (unsigned long i = 0; i < nitems; i++) {
      if (atoms[i] == hidden_atom) {
        is_hidden = TRUE;
        break;
      }
    }
    XFree (data);
  }

  return is_hidden;
}

/* The streaming thread may be calling SETPLANE: serialise with rendering. */
static void
hide_plane (GstSun4iXImageSink *self)
{
  g_mutex_lock (&self->render_lock);
  sun4i_drm_hide_plane (self);
  g_mutex_unlock (&self->render_lock);
}

static gpointer
event_thread_func (gpointer data)
{
  GstSun4iXImageSink *self = GST_SUN4I_XIMAGESINK (data);
  Atom wm_delete = XInternAtom (self->xdisplay, "WM_DELETE_WINDOW", False);

  GST_DEBUG_OBJECT (self, "Event thread started");

  while (self->event_thread_run) {
    /* Poll for X events — non-blocking with short sleep */
    while (XPending (self->xdisplay) > 0) {
      XEvent xev;
      XNextEvent (self->xdisplay, &xev);

      switch (xev.type) {
        case ConfigureNotify: {
          XConfigureEvent *cev = &xev.xconfigure;
          Window child;
          gint abs_x, abs_y;

          /* Get absolute screen coordinates */
          XTranslateCoordinates (self->xdisplay, self->xwindow,
              DefaultRootWindow (self->xdisplay), 0, 0,
              &abs_x, &abs_y, &child);

          g_mutex_lock (&self->win_lock);
          self->win_x = abs_x;
          self->win_y = abs_y;
          self->win_w = cev->width;
          self->win_h = cev->height;
          g_mutex_unlock (&self->win_lock);

          GST_LOG_OBJECT (self, "ConfigureNotify: abs=%d,%d size=%dx%d",
              abs_x, abs_y, cev->width, cev->height);
          break;
        }

        case VisibilityNotify: {
          gboolean visible =
              (xev.xvisibility.state != VisibilityFullyObscured);

          g_mutex_lock (&self->win_lock);
          self->win_visible = visible;
          g_mutex_unlock (&self->win_lock);

          if (!visible)
            hide_plane (self);

          GST_LOG_OBJECT (self, "VisibilityNotify: %s",
              visible ? "visible" : "obscured");
          break;
        }

        case UnmapNotify:
          g_mutex_lock (&self->win_lock);
          self->win_visible = FALSE;
          g_mutex_unlock (&self->win_lock);
          hide_plane (self);
          GST_LOG_OBJECT (self, "UnmapNotify: hiding plane");
          break;

        case MapNotify:
          g_mutex_lock (&self->win_lock);
          self->win_visible = TRUE;
          g_mutex_unlock (&self->win_lock);
          GST_LOG_OBJECT (self, "MapNotify: window mapped");
          break;

        case Expose:
          /* Trigger redraw of last frame via GstVideoOverlay::expose */
          if (self->last_buffer) {
            GstVideoOverlay *overlay = GST_VIDEO_OVERLAY (self);
            gst_video_overlay_expose (overlay);
          }
          break;

        case ClientMessage:
          if ((Atom) xev.xclient.data.l[0] == wm_delete) {
            /* Like xvimagesink: stop showing frames and fail the pipeline. */
            GST_DEBUG_OBJECT (self, "WM_DELETE_WINDOW received");
            g_mutex_lock (&self->render_lock);
            self->window_closed = TRUE;
            sun4i_drm_hide_plane (self);
            g_mutex_unlock (&self->render_lock);
            XUnmapWindow (self->xdisplay, self->xwindow);
            XFlush (self->xdisplay);
            GST_ELEMENT_ERROR (self, RESOURCE, NOT_FOUND,
                ("Output window was closed"), (NULL));
          }
          break;

        default:
          break;
      }
    }

    /* Also periodically check for minimize via _NET_WM_STATE_HIDDEN,
     * since some WMs don't send VisibilityNotify for minimize */
    if (self->xwindow) {
      gboolean hidden = check_window_hidden (self->xdisplay, self->xwindow);
      g_mutex_lock (&self->win_lock);
      if (hidden && self->win_visible) {
        self->win_visible = FALSE;
        g_mutex_unlock (&self->win_lock);
        hide_plane (self);
      } else {
        g_mutex_unlock (&self->win_lock);
      }
    }

    g_usleep (10000); /* 10ms poll interval */
  }

  GST_DEBUG_OBJECT (self, "Event thread stopped");
  return NULL;
}

gboolean
sun4i_x11_start_event_thread (GstSun4iXImageSink *self)
{
  if (self->event_thread)
    return TRUE;

  self->event_thread_run = TRUE;
  self->event_thread = g_thread_new ("sun4i-x11-events", event_thread_func,
      self);

  return (self->event_thread != NULL);
}

/* --- Get cached window rect --- */

void
sun4i_x11_get_window_rect (GstSun4iXImageSink *self,
    gint *x, gint *y, gint *w, gint *h, gboolean *visible)
{
  g_mutex_lock (&self->win_lock);
  *x = self->win_x;
  *y = self->win_y;
  *w = self->win_w;
  *h = self->win_h;
  *visible = self->win_visible;
  g_mutex_unlock (&self->win_lock);
}
