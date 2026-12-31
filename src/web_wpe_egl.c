#include "web_wpe_platform_internal.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <string.h>

static GLuint xw_wpe_compile_shader(GLenum type, const char *src) {
  GLuint shader = glCreateShader(type);
  glShaderSource(shader, 1, &src, NULL);
  glCompileShader(shader);
  GLint ok = 0;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    glDeleteShader(shader);
    return 0;
  }
  return shader;
}

gboolean xw_wpe_egl_init(XWWpeDisplay *self) {
  XWWindow *win = self->win;
  const char *step = "display";
#ifdef EGL_VERSION_1_5
  EGLDisplay dpy =
      eglGetPlatformDisplay(EGL_PLATFORM_X11_KHR, win->dpy, NULL);
#else
  EGLDisplay dpy = EGL_NO_DISPLAY;
#endif
  if (dpy == EGL_NO_DISPLAY)
    dpy = eglGetDisplay((EGLNativeDisplayType)win->dpy);
  if (dpy == EGL_NO_DISPLAY)
    goto fail;
  if (!eglInitialize(dpy, NULL, NULL))
    goto fail;
  self->egl_dpy = dpy;
  step = "config";

  Visual *visual =
      win->visual ? win->visual : DefaultVisual(win->dpy, win->screen);
  EGLint cfg_attrs[] = {
      EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
      EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
      EGL_NATIVE_VISUAL_ID, (EGLint)XVisualIDFromVisual(visual),
      EGL_NONE,
  };
  EGLint ncfg = 0;
  if (!eglChooseConfig(dpy, cfg_attrs, &self->egl_cfg, 1, &ncfg) ||
      ncfg < 1)
    goto fail;
  step = "bind-api";
  if (!eglBindAPI(EGL_OPENGL_ES_API))
    goto fail;
  step = "context";
  EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
  self->egl_ctx = eglCreateContext(dpy, self->egl_cfg, EGL_NO_CONTEXT,
                                   ctx_attrs);
  if (self->egl_ctx == EGL_NO_CONTEXT)
    goto fail;
  step = "surface";
  XSync(win->dpy, False);
  self->egl_surf = eglCreateWindowSurface(
      dpy, self->egl_cfg, (EGLNativeWindowType)win->win, NULL);
  if (self->egl_surf == EGL_NO_SURFACE)
    goto fail;
  step = "make-current";
  if (!eglMakeCurrent(dpy, self->egl_surf, self->egl_surf, self->egl_ctx))
    goto fail;
  eglSwapInterval(dpy, 1);
  step = "ext";
  self->image_target = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)
      eglGetProcAddress("glEGLImageTargetTexture2DOES");
  if (!self->image_target)
    goto fail;
  step = "shader";

  static const char *vs =
      "attribute vec2 a_pos;\n"
      "varying vec2 v_uv;\n"
      "void main() {\n"
      "  v_uv = vec2(a_pos.x * 0.5 + 0.5, 0.5 - a_pos.y * 0.5);\n"
      "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
      "}\n";
  static const char *fs =
      "precision mediump float;\n"
      "uniform sampler2D u_tex;\n"
      "varying vec2 v_uv;\n"
      "void main() {\n"
      "  gl_FragColor = texture2D(u_tex, v_uv);\n"
      "}\n";
  GLuint vsh = xw_wpe_compile_shader(GL_VERTEX_SHADER, vs);
  GLuint fsh = xw_wpe_compile_shader(GL_FRAGMENT_SHADER, fs);
  if (!vsh || !fsh) {
    if (vsh)
      glDeleteShader(vsh);
    if (fsh)
      glDeleteShader(fsh);
    goto fail;
  }
  self->egl_prog = glCreateProgram();
  glAttachShader(self->egl_prog, vsh);
  glAttachShader(self->egl_prog, fsh);
  glBindAttribLocation(self->egl_prog, 0, "a_pos");
  glLinkProgram(self->egl_prog);
  glDeleteShader(vsh);
  glDeleteShader(fsh);
  GLint linked = 0;
  glGetProgramiv(self->egl_prog, GL_LINK_STATUS, &linked);
  if (!linked)
    goto fail;
  step = "texture";
  self->egl_u_tex = glGetUniformLocation(self->egl_prog, "u_tex");
  glGenTextures(1, &self->egl_tex);
  glBindTexture(GL_TEXTURE_2D, self->egl_tex);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  const char *egl_exts = eglQueryString(self->egl_dpy, EGL_EXTENSIONS);
  if (egl_exts && strstr(egl_exts, "EGL_ANDROID_native_fence_sync")) {
    self->egl_dup_native_fd =
        (PFNEGLDUPNATIVEFENCEFDANDROIDPROC)eglGetProcAddress(
            "eglDupNativeFenceFDANDROID");
    if (self->egl_dup_native_fd)
      self->explicit_ok = 1;
  }
  self->egl_ok = 1;
  return TRUE;

fail:
  g_warning("WPE X11 EGL init failed at %s", step);
  return FALSE;
}

void xw_wpe_egl_fini(XWWpeDisplay *self) {
  if (self->egl_dpy == EGL_NO_DISPLAY)
    return;
  if (self->egl_ok) {
    eglMakeCurrent(self->egl_dpy, self->egl_surf, self->egl_surf,
                   self->egl_ctx);
    if (self->egl_tex)
      glDeleteTextures(1, &self->egl_tex);
    if (self->egl_prog)
      glDeleteProgram(self->egl_prog);
  }
  eglMakeCurrent(self->egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE,
                 EGL_NO_CONTEXT);
  if (self->egl_surf != EGL_NO_SURFACE)
    eglDestroySurface(self->egl_dpy, self->egl_surf);
  if (self->egl_ctx != EGL_NO_CONTEXT)
    eglDestroyContext(self->egl_dpy, self->egl_ctx);
}
