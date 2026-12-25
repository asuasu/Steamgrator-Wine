/* <gst/gl/gl.h> for winegstreamer's unix side on Horizon: GStreamer is built without gst-gl (no
 * desktop GL/EGL display here). gst_gl_display_new() returns NULL, so wg_init_gstreamer leaves
 * gl_display NULL and every parser takes winegstreamer's own non-OpenGL path (use_opengl false). */
#ifndef HZ_COMPAT_GST_GL_H
#define HZ_COMPAT_GST_GL_H

#include <gst/gst.h>

G_BEGIN_DECLS

typedef struct _GstGLDisplay GstGLDisplay;

#define GST_GL_DISPLAY_CONTEXT_TYPE "gst.gl.GLDisplay"

static inline GstGLDisplay *gst_gl_display_new(void)
{
    return NULL;
}

static inline void gst_context_set_gl_display(GstContext *context, GstGLDisplay *display)
{
    (void)context; (void)display;
}

G_END_DECLS

#endif
