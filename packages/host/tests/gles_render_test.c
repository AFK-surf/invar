// Headless EGL/GLES3 regression tests for packages/host/native/gles_render.h:
// verifies lookahead glass batching, direct-to-slot blur, instance-texture trailing kind-12 trimming,
// exact kind-12 shape-segment slicing with zero-copy fast-reject slot matching,
// conservative blocking rules, slot-pinning budget, and partial multi-rect redraws; what is under an opaque ground left
// out of a capture (under_floor), a slot shown where its glass and all under it have moved (nav_exit_slide_profile),
// and each render pass's pixels (chat_scroll_profile, GLES_PASS_LOG=1).
#include <epoxy/gl.h>
#include <epoxy/egl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>
#include "moonbit.h"
#include "corner_sl.h"

#define LOG(...) (fprintf(stderr, "gles_render_test: " __VA_ARGS__), fputc('\n', stderr))
#define MB_STREAM_TEX 4194304
#define MB_VIEW_TEX 8388608
#define MB_LAYER_TEX 12582912

#define MB_VIEWS_UNDER 1
static GLuint test_under_white_tex;
static GLuint test_pic_tex;
// (a plain white picture, image id 41: a picture's smooth fade drawn byte for byte as a white box's)
static GLuint test_white_pic_tex;
static GLuint test_dark_pic_tex;
static int test_under_tid;
static int view_under(int tid) { return test_under_tid && tid == test_under_tid; }
// (view_parts_pixels: a native view's picture, its id, and the part of its content it holds: top, height)
static GLuint test_view_tex;
static int test_view_tid;
static float test_view_top, test_view_height = 1.0f;
static GLuint mb_layer_gl_tex(int id);
static GLuint image_tex(int id) {
  if (id > MB_LAYER_TEX) return mb_layer_gl_tex(id - MB_LAYER_TEX);
  if (id == 1 && test_pic_tex) return test_pic_tex;
  if (id == 41 && test_white_pic_tex) return test_white_pic_tex;
  if (id == 42 && test_dark_pic_tex) return test_dark_pic_tex;
  if (test_view_tid && id == test_view_tid) return test_view_tex;
  if (id > MB_VIEW_TEX && id <= MB_LAYER_TEX && view_under(id)) {
    if (!test_under_white_tex) {
      static const uint8_t white[4] = {255, 255, 255, 255};
      glGenTextures(1, &test_under_white_tex);
      glBindTexture(GL_TEXTURE_2D, test_under_white_tex);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }
    return test_under_white_tex;
  }
  return 0;
}
static void view_parts_in(int tid, int32_t start, int32_t end);

// Detect texture-FBO feedback loops that strict GLES3 drivers reject even if llvmpipe allows them.
static int feedback_loops;
static void feedback_seen(void) {
  GLint fb = 0, type = 0, tex = 0, p = 0, n = 0, unit_was = 0;
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &fb);
  if (!fb) return;
  glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                        GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &type);
  if (type != GL_TEXTURE) return;
  glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                        GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &tex);
  glGetIntegerv(GL_CURRENT_PROGRAM, &p);
  if (!p || !tex) return;
  glGetProgramiv(p, GL_ACTIVE_UNIFORMS, &n);
  glGetIntegerv(GL_ACTIVE_TEXTURE, &unit_was);
  for (GLint i = 0; i < n; i++) {
    char name[64];
    GLint size = 0, unit = 0, bound = 0;
    GLenum utype = 0;
    glGetActiveUniform(p, (GLuint)i, sizeof name, NULL, &size, &utype, name);
    if (utype != GL_SAMPLER_2D) continue;
    glGetUniformiv(p, glGetUniformLocation(p, name), &unit);
    glActiveTexture(GL_TEXTURE0 + unit);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
    if (bound == tex) {
      if (!feedback_loops) {
        fprintf(stderr, "gles_render_test: feedback loop: %s on unit %d samples texture %d drawn into\n", name, unit,
                tex);
      }
      feedback_loops++;
    }
  }
  glActiveTexture((GLenum)unit_was);
}

// (the frame's instances written into inst_tex (gles_render.h): frames written, each from its first texel, and the
// bytes; a blur layer's composite, one of bl_comp_ring, not among them. The last RGBA float upload's texture and size:
// inst_ring)
static GLuint inst_tex;
static int sim_inst_storage_fail;
static int inst_uploads;
static size_t inst_upload_bytes;
static GLuint last_f32_sub_tex;
// (inst_ring: the stage being timed, gs.cur, at each upload of a frame's instances, while inst_up_stage_on)
static int test_gs_cur(void);
static int inst_up_stage_on, inst_up_stage_n, inst_up_stage_main;
static GLsizei last_f32_sub_w, last_f32_sub_h;
static int rgba32f_made;

// How each render pass (a draw framebuffer bound in place of another) begins, by what kind of framebuffer it is: a
// tiler (TBDR) loads what the attachment held into its tiles unless the pass begins with a discard
// (glInvalidateFramebuffer) or a clear. PASS_OPS on: counted (chat_scroll_profile).
enum { PC_TARGET, PC_CANVAS, PC_LV0, PC_LV, PC_SLOT, PC_AD, PC_AD_PEAK, PC_BL_PY, PC_VEIL, PC_OTHER, PC_N };
enum { PO_LOAD, PO_DISCARD, PO_CLEAR_FULL, PO_CLEAR_PART, PO_N };
static const char *const pc_names[PC_N] = {"target", "canvas", "lv0", "lv1-4", "slot", "ad_fb", "ad_peak_fb", "bl_py",
                                           "veil_fb", "other"};
static int pass_ops_on;
static int pass_ops[PC_N][PO_N];
static int pass_pending;
static GLuint pass_fb;
static int pass_cat(GLuint fb);
static void pass_open(GLuint fb) {
  pass_pending = 1;
  pass_fb = fb;
}
static void pass_first(int op) {
  if (!pass_pending) return;
  pass_pending = 0;
  if (pass_ops_on) pass_ops[pass_cat(pass_fb)][op]++;
}
static int fb_blits;
static int fb_binds;
// (age_sequence) the surface simulated: draws, clears and blits into it this frame, and the scissor of each pass's ground
// (the first draw of a pass drawn in part: draw_into_rects), in the order drawn
static GLuint age_target;
static int age_target_ops;
static int age_grounds_n;
static GLint age_grounds[16][4];
static GLuint current_draw_fb;
static void age_target_note(void) {
  if (age_target && current_draw_fb == age_target) age_target_ops++;
}
static int target_fb_resolves;
static GLuint tracked_target_fb;

static void checked_buffer_data(GLenum target, GLsizeiptr size, const void *data, GLenum usage) {
  epoxy_glBufferData(target, size, data, usage);
}

static GLenum sim_gl_err;
static int fail_sub_image; // (the next that many out of memory: the error found after)
static void checked_tex_sub_image_2d(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum format,
                                     GLenum type, const void *data) {
  if (target == GL_TEXTURE_2D && format == GL_RGBA && type == GL_FLOAT) {
    GLint b = 0;
    epoxy_glGetIntegerv(GL_TEXTURE_BINDING_2D, &b);
    last_f32_sub_tex = (GLuint)b;
    last_f32_sub_w = w;
    last_f32_sub_h = h;
  }
  if (inst_tex && target == GL_TEXTURE_2D && format == GL_RGBA && type == GL_FLOAT) {
    GLint bound = 0;
    epoxy_glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
    if ((GLuint)bound == inst_tex) {
      if (x == 0 && y == 0) inst_uploads++;
      if (x == 0 && y == 0 && inst_up_stage_on) {
        inst_up_stage_n++;
        if (test_gs_cur() == 0) inst_up_stage_main++;
      }
      inst_upload_bytes += (size_t)w * (size_t)h * 16;
    }
  }
  epoxy_glTexSubImage2D(target, level, x, y, w, h, format, type, data);
  if (fail_sub_image > 0) {
    fail_sub_image--;
    sim_gl_err = GL_OUT_OF_MEMORY;
  }
}

// (each glBindFramebuffer as it was called, target and framebuffer, while bind_log_on: gpu_stages)
static int bind_log_on, bind_log_n;
static unsigned bind_log[8192][2];
static void checked_bind_fb(GLenum target, GLuint fb) {
  fb_binds++;
  if (bind_log_on && bind_log_n < 8192) {
    bind_log[bind_log_n][0] = target;
    bind_log[bind_log_n][1] = fb;
    bind_log_n++;
  }
  if (target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER) {
    if (fb != current_draw_fb) pass_open(fb);
    if (tracked_target_fb && current_draw_fb == tracked_target_fb && fb != tracked_target_fb) {
      target_fb_resolves++;
    }
    current_draw_fb = fb;
  }
  epoxy_glBindFramebuffer(target, fb);
}

// (pixels written by the post passes (one triangle over the viewport, cut by the scissor) and by blits, by what kind of
// framebuffer they are written into: chat_scroll_profile's; instanced draws not counted)
static double pass_px[PC_N];
static int pass_log;
static int pass_post_draws[PC_N];
static GLint vp_now[4];
static void checked_viewport(GLint x, GLint y, GLsizei w, GLsizei h) {
  vp_now[0] = x; vp_now[1] = y; vp_now[2] = w; vp_now[3] = h;
  epoxy_glViewport(x, y, w, h);
}
static double px_in_view(void) {
  double w = vp_now[2], h = vp_now[3];
  if (epoxy_glIsEnabled(GL_SCISSOR_TEST)) {
    GLint b[4];
    epoxy_glGetIntegerv(GL_SCISSOR_BOX, b);
    double x0 = fmax(vp_now[0], b[0]), y0 = fmax(vp_now[1], b[1]);
    double x1 = fmin(vp_now[0] + vp_now[2], b[0] + b[2]), y1 = fmin(vp_now[1] + vp_now[3], b[1] + b[3]);
    w = fmax(x1 - x0, 0.0);
    h = fmax(y1 - y0, 0.0);
  }
  return w * h;
}
// (shift_trim) blits into either canvas and the pixels they write: a scroll's copy (canvas_shift_blit)
static int canvas_blit_n;
static double canvas_blit_px;
static void checked_blit_fb(GLint sx0, GLint sy0, GLint sx1, GLint sy1, GLint dx0, GLint dy0, GLint dx1, GLint dy1,
                            GLbitfield mask, GLenum filter) {
  fb_blits++;
  if (current_draw_fb && pass_cat(current_draw_fb) == PC_CANVAS) {
    canvas_blit_n++;
    canvas_blit_px += fabs((double)(dx1 - dx0) * (double)(dy1 - dy0));
  }
  age_target_note();
  if (pass_ops_on) pass_px[pass_cat(current_draw_fb)] += fabs((double)(dx1 - dx0) * (double)(dy1 - dy0));
  if (pass_log)
    printf("gles_render_test:     blit into %s %dx%d (%.0fk px)\n", pc_names[pass_cat(current_draw_fb)], dx1 - dx0,
           dy1 - dy0, fabs((double)(dx1 - dx0) * (double)(dy1 - dy0)) / 1000.0);
  pass_first(PO_LOAD);
  epoxy_glBlitFramebuffer(sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, mask, filter);
}

static int plain_draws;
static float u4_last[2][4];
static void checked_uniform4f(GLint loc, GLfloat x, GLfloat y, GLfloat z, GLfloat w) {
  memcpy(u4_last[0], u4_last[1], sizeof u4_last[0]);
  u4_last[1][0] = x; u4_last[1][1] = y; u4_last[1][2] = z; u4_last[1][3] = w;
  epoxy_glUniform4f(loc, x, y, z, w);
}
static int pass_cat(GLuint fb);
static void sim_tiles_unloaded_ex(int is_draw);
// (the largest deviation a pass of mode 7 was drawn with: blur_fused)
static float mode7_sg_max;
static void checked_draw_arrays(GLenum mode, GLint first, GLsizei count) {
  plain_draws++;
  age_target_note();
  if (u4_last[0][2] == 7.0f && u4_last[0][3] > mode7_sg_max) mode7_sg_max = u4_last[0][3];
  sim_tiles_unloaded_ex(1);
  if (pass_log) {
    printf("gles_render_test:     pass into %s %dx%d (%.0fk px) mode=%.0f sg=%.2f\n", pc_names[pass_cat(current_draw_fb)],
           vp_now[2], vp_now[3], px_in_view() / 1000.0, u4_last[0][2], u4_last[0][3]);
  }
  if (pass_ops_on) {
    int c = pass_cat(current_draw_fb);
    pass_px[c] += px_in_view();
    pass_post_draws[c]++;
  }
  pass_first(PO_LOAD);
  feedback_seen();
  epoxy_glDrawArrays(mode, first, count);
}

static int age_ground;
static int instanced_draws;
static void checked_draw_arrays_instanced(GLenum mode, GLint first, GLsizei count, GLsizei n) {
  if (age_target && current_draw_fb == age_target && !age_ground)
    age_ground = epoxy_glIsEnabled(GL_SCISSOR_TEST) ? (int)px_in_view() : -1;
  if (age_target && current_draw_fb == age_target && n == 1 && count == 6 && epoxy_glIsEnabled(GL_SCISSOR_TEST) &&
      !epoxy_glIsEnabled(GL_BLEND) && age_grounds_n < 16) {
    epoxy_glGetIntegerv(GL_SCISSOR_BOX, age_grounds[age_grounds_n]);
    age_grounds_n++;
  }
  age_target_note();
  instanced_draws++;
  sim_tiles_unloaded_ex(1);
  pass_first(PO_LOAD);
  feedback_seen();
  epoxy_glDrawArraysInstanced(mode, first, count, n);
}

static int sim_max_2d;
static int sim_max_3d;
static int sim_reject_3d_over;
static GLenum sim_storage_3d_error = GL_INVALID_VALUE;
static size_t atlas_storage_bytes, atlas_copy_texels;
static int atlas_copy_calls;
static int sim_tex_storage_3d_calls;
static int sim_tex_storage_3d_fails;
static GLenum sim_f16_2d_err;
static int sim_f16_2d_calls;
static int sim_rgba8_2d_calls;
static int sim_rgb10a2_2d_calls;
static GLenum sim_gl_err;

// Leave a real texture without storage. Track deletion before the driver can recycle either name.
static int storage_at, storage_n, storage_lost, storage_persistent, storage_oom, incomplete, storage_leaks;
static GLuint lost_tex, lost_fb;
static void checked_delete_textures(GLsizei n, const GLuint *names) {
  for (int i = 0; i < n; i++) if (names[i] == lost_tex) lost_tex = 0;
  epoxy_glDeleteTextures(n, names);
}
static void sim_discarded_drop(GLuint fb);
static void checked_delete_fbs(GLsizei n, const GLuint *names) {
  for (int i = 0; i < n; i++) {
    if (names[i] == lost_fb) lost_fb = 0;
    // (a deleted name the driver may hand out again is no longer discarded, nor the target counted or the surface
    // simulated: surface_age_test's buffers came back as shift_trim's canvas, its blits then counted as the target's.
    // One bound is unbound, as GL does.)
    sim_discarded_drop(names[i]);
    if (names[i] == tracked_target_fb) tracked_target_fb = 0;
    if (names[i] == age_target) age_target = 0;
    if (names[i] == current_draw_fb) current_draw_fb = 0;
  }
  epoxy_glDeleteFramebuffers(n, names);
}

static int int_reads;
static void checked_get_integerv(GLenum pname, GLint *params) {
  int_reads++;
  if (pname == GL_MAX_TEXTURE_SIZE && sim_max_2d > 0) {
    *params = sim_max_2d;
    return;
  }
  if (pname == GL_MAX_3D_TEXTURE_SIZE && sim_max_3d > 0) {
    *params = sim_max_3d;
    return;
  }
  epoxy_glGetIntegerv(pname, params);
}

// Every new 2D texture of the renderer's formats filled with a loud non-zero value before the renderer sees it: a
// driver (llvmpipe) zero-fills new storage, which would hide a texel the renderer shows without ever writing or clearing
// it; a tiler's driver does not. Never reads glGetError (that would swallow an error the code under test checks): when
// the storage itself failed the upload fails too and the first error is the one kept.
static int failed; // (defined with CHECK below)
static void tex_poison_2d(GLenum target, GLsizei levels, GLenum internalformat, GLsizei width, GLsizei height) {
  if (target != GL_TEXTURE_2D || width <= 0 || height <= 0 || levels <= 0) return;
  GLenum format, type;
  size_t bpp;
  unsigned char texel[16];
  if (internalformat == GL_RGBA8) {
    const uint32_t v = 0xFFDD22EEu; // bytes EE 22 DD FF
    format = GL_RGBA; type = GL_UNSIGNED_BYTE; bpp = 4;
    memcpy(texel, &v, 4);
  } else if (internalformat == GL_RGB10_A2) {
    const uint32_t v = 900u | (100u << 10) | (850u << 20) | (3u << 30);
    format = GL_RGBA; type = GL_UNSIGNED_INT_2_10_10_10_REV; bpp = 4;
    memcpy(texel, &v, 4);
  } else if (internalformat == GL_RGBA16F) {
    const float v[4] = {0.93f, 0.13f, 0.86f, 1.0f};
    format = GL_RGBA; type = GL_FLOAT; bpp = 16;
    memcpy(texel, v, 16);
  } else if (internalformat == GL_R8) {
    format = GL_RED; type = GL_UNSIGNED_BYTE; bpp = 1;
    texel[0] = 0xA5;
  } else if (internalformat == GL_RGBA32F) {
    // (an instance's texels never written read as these: a rect far off, a kind none draws, a colour past white)
    const float v[4] = {-31337.0f, 4.0e6f, 777.5f, -12345.25f};
    format = GL_RGBA; type = GL_FLOAT; bpp = 16;
    memcpy(texel, v, 16);
  } else {
    return;
  }
  static unsigned char *buf;
  static size_t buf_cap;
  size_t need = (size_t)width * (size_t)height * bpp;
  if (need > buf_cap) {
    unsigned char *nb = realloc(buf, need);
    if (!nb) {
      fprintf(stderr, "%s:%d: failed: tex_poison_2d realloc(%zu) failed\n", __FILE__, __LINE__, need);
      failed++;
      return;
    }
    buf = nb;
    buf_cap = need;
  }
  for (size_t i = 0; i < need; i += bpp) memcpy(buf + i, texel, bpp);
  GLint align = 4, row_len = 0, skip_px = 0, skip_rows = 0, pbo = 0;
  epoxy_glGetIntegerv(GL_UNPACK_ALIGNMENT, &align);
  epoxy_glGetIntegerv(GL_UNPACK_ROW_LENGTH, &row_len);
  epoxy_glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &skip_px);
  epoxy_glGetIntegerv(GL_UNPACK_SKIP_ROWS, &skip_rows);
  epoxy_glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &pbo);
  if (pbo) epoxy_glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
  epoxy_glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  epoxy_glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
  epoxy_glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
  epoxy_glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
  for (GLsizei l = 0; l < levels; l++) {
    GLsizei lw = width >> l, lh = height >> l;
    if (lw < 1) lw = 1;
    if (lh < 1) lh = 1;
    epoxy_glTexSubImage2D(GL_TEXTURE_2D, l, 0, 0, lw, lh, format, type, buf);
  }
  epoxy_glPixelStorei(GL_UNPACK_ALIGNMENT, align);
  epoxy_glPixelStorei(GL_UNPACK_ROW_LENGTH, row_len);
  epoxy_glPixelStorei(GL_UNPACK_SKIP_PIXELS, skip_px);
  epoxy_glPixelStorei(GL_UNPACK_SKIP_ROWS, skip_rows);
  if (pbo) epoxy_glBindBuffer(GL_PIXEL_UNPACK_BUFFER, (GLuint)pbo);
}

static void checked_tex_storage_2d(GLenum target, GLsizei levels, GLenum internalformat, GLsizei width, GLsizei height) {
  if (internalformat == GL_RGBA32F) {
    // (the instances' textures: not among the storage the failure simulations count; sim_inst_storage_fail: none made,
    // as a driver out of memory leaves it)
    if (sim_inst_storage_fail) return;
    rgba32f_made++;
    epoxy_glTexStorage2D(target, levels, internalformat, width, height);
    tex_poison_2d(target, levels, internalformat, width, height);
    return;
  }
  if (internalformat == GL_RGBA16F) {
    sim_f16_2d_calls++;
    if (sim_f16_2d_err != GL_NO_ERROR) {
      sim_gl_err = sim_f16_2d_err;
      return;
    }
  } else if (internalformat == GL_RGBA8) {
    sim_rgba8_2d_calls++;
  } else if (internalformat == GL_RGB10_A2) {
    sim_rgb10a2_2d_calls++;
  }
  if (storage_at && ++storage_n >= storage_at && (!storage_lost || storage_persistent)) {
    GLint t = 0;
    epoxy_glGetIntegerv(GL_TEXTURE_BINDING_2D, &t);
    if (t && !lost_tex && !lost_fb) lost_tex = (GLuint)t;
    else storage_leaks++;
    storage_lost++;
    if (storage_oom) sim_gl_err = GL_OUT_OF_MEMORY;
    return;
  }
  epoxy_glTexStorage2D(target, levels, internalformat, width, height);
  tex_poison_2d(target, levels, internalformat, width, height);
}

static void checked_tex_storage_3d(GLenum target, GLsizei levels, GLenum internalformat, GLsizei width, GLsizei height,
                                   GLsizei depth) {
  sim_tex_storage_3d_calls++;
  if (target == GL_TEXTURE_2D_ARRAY && sim_reject_3d_over > 0 &&
      (width > sim_reject_3d_over || height > sim_reject_3d_over)) {
    sim_tex_storage_3d_fails++;
    sim_gl_err = sim_storage_3d_error;
    return;
  }
  atlas_storage_bytes += (size_t)width * height * depth * (internalformat == GL_RGBA8 ? 4 : 1);
  epoxy_glTexStorage3D(target, levels, internalformat, width, height, depth);
}

static int gl_error_checks;
static GLenum checked_get_error(void) {
  gl_error_checks++;
  if (sim_gl_err != GL_NO_ERROR) {
    GLenum e = sim_gl_err;
    sim_gl_err = GL_NO_ERROR;
    return e;
  }
  return epoxy_glGetError();
}

static int tex_level_checks;
static void checked_tex_level(GLenum target, GLint level, GLenum pname, GLint *value) {
  tex_level_checks++;
  epoxy_glGetTexLevelParameteriv(target, level, pname, value);
}

static int fb_status_checks, fail_fb_status; // (`fail_fb_status`: the next that many said unsupported)
static GLenum checked_check_fb_status(GLenum target) {
  fb_status_checks++;
  GLenum status = epoxy_glCheckFramebufferStatus(target);
  if (fail_fb_status > 0) {
    fail_fb_status--;
    return GL_FRAMEBUFFER_UNSUPPORTED;
  }
  if (storage_at && lost_tex && status != GL_FRAMEBUFFER_COMPLETE) {
    incomplete++;
    lost_fb = current_draw_fb;
  }
  return status;
}

static int uniform4fv_calls;
static void checked_uniform4fv(GLint loc, GLsizei count, const GLfloat *val) {
  uniform4fv_calls++;
  epoxy_glUniform4fv(loc, count, val);
}

static int fb_invalidates;
static int fb_invalidates_while_scissored;
// The framebuffers that keep state from one pass to the next, each pass drawing only the slots that changed (ad_fb,
// veil_fb, ad_peak_fb): how often one was discarded, all told. Never: see sim_sticky_discard.
static int kept_state_discards;
// A tiler as some phones have it, played on llvmpipe (which runs each call in turn and shows none of this): what
// glInvalidateFramebuffer discards stays discarded until a pass draws into it, a glBlitFramebuffer between the two (run
// apart from the pass) not counted, and that pass begins without a load, its tiles holding what the pass before left in
// them. On: as the first draw (or scissored clear) after a discard is made, the whole attachment is filled with
// SIM_TILE (a light page); a clear of all of it first, and nothing is. Framebuffers of the app's own only (not 0), the
// table emptied as a context goes. On for every test but those that compare a tiler with llvmpipe by turning it off
// and on.
#define SIM_DISCARDED_MAX 1024
static int sim_sticky_discard = 1;
static GLuint sim_discarded[SIM_DISCARDED_MAX];
static int sim_discarded_n;
// (a discarded framebuffer the table had no room for: never, or a discard would go unsimulated)
static int sim_discarded_overflows;
// (a scissored draw the first into a framebuffer (not 0) since its discard, blits between not counted: never. On a
// tiler it draws its part over tiles holding what the pass before left, and whatever the blits put outside that part
// is lost. A scissored clear is not counted: blur_into clears lv[0] scissored to a capture's rectangle and copies the
// same rectangle over it, keeping nothing of what the level held)
static int sticky_discard_scissored_draws;
static const GLfloat SIM_TILE[4] = {0xF5 / 255.0f, 0xF3 / 255.0f, 0xEF / 255.0f, 1.0f};
static int sim_discarded_take(void) {
  GLint fb = 0;
  epoxy_glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &fb);
  for (int i = 0; i < sim_discarded_n; i++) {
    if (sim_discarded[i] != (GLuint)fb) continue;
    sim_discarded[i] = sim_discarded[--sim_discarded_n];
    return 1;
  }
  return 0;
}
static void sim_discarded_drop(GLuint fb) {
  for (int i = 0; i < sim_discarded_n; i++) {
    if (sim_discarded[i] != fb) continue;
    sim_discarded[i] = sim_discarded[--sim_discarded_n];
    return;
  }
}
static void sim_tiles_unloaded_ex(int is_draw) {
  if (!sim_discarded_n || !sim_discarded_take()) return;
  GLboolean scissored = epoxy_glIsEnabled(GL_SCISSOR_TEST);
  if (is_draw && scissored) sticky_discard_scissored_draws++;
  GLfloat was[4];
  epoxy_glGetFloatv(GL_COLOR_CLEAR_VALUE, was);
  epoxy_glDisable(GL_SCISSOR_TEST);
  epoxy_glClearColor(SIM_TILE[0], SIM_TILE[1], SIM_TILE[2], SIM_TILE[3]);
  epoxy_glClear(GL_COLOR_BUFFER_BIT);
  epoxy_glClearColor(was[0], was[1], was[2], was[3]);
  if (scissored) epoxy_glEnable(GL_SCISSOR_TEST);
}
// (lv[0] discarded or cleared while a lookahead chain's capture is copied into it and drawn over: never)
static int chain_lv0_discards;
static int chain_on_lv0(void);
static void checked_invalidate_fb(GLenum target, GLsizei numAttachments, const GLenum *attachments) {
  fb_invalidates++;
  if (chain_on_lv0()) chain_lv0_discards++;
  if (glIsEnabled(GL_SCISSOR_TEST)) fb_invalidates_while_scissored++;
  pass_first(PO_DISCARD);
  GLint fb = 0;
  epoxy_glGetIntegerv(target == GL_READ_FRAMEBUFFER ? GL_READ_FRAMEBUFFER_BINDING : GL_DRAW_FRAMEBUFFER_BINDING, &fb);
  int cat = pass_cat((GLuint)fb);
  if (cat == PC_AD || cat == PC_VEIL || cat == PC_AD_PEAK) kept_state_discards++;
  if (sim_sticky_discard && fb != 0 && target != GL_READ_FRAMEBUFFER) {
    int known = 0;
    for (int i = 0; i < sim_discarded_n; i++) known |= sim_discarded[i] == (GLuint)fb;
    if (!known && sim_discarded_n < SIM_DISCARDED_MAX) sim_discarded[sim_discarded_n++] = (GLuint)fb;
    else if (!known) sim_discarded_overflows++;
  }
  epoxy_glInvalidateFramebuffer(target, numAttachments, attachments);
}

static int track_scratch_clears;
static GLuint scratch_clear_ignore_fb;
static GLuint scratch_clear_ignore_fb2;
static int fb_scratch_clears_scissored;
static int fb_scratch_clears_unscissored;
static int fb_scratch_clear_max_w;
static int fb_scratch_clear_max_h;
static void checked_clear(GLbitfield mask) {
  age_target_note();
  if (chain_on_lv0()) chain_lv0_discards++;
  pass_first(glIsEnabled(GL_SCISSOR_TEST) ? PO_CLEAR_PART : PO_CLEAR_FULL);
  // (sim_sticky_discard: a clear of a part begins the pass as a draw does; one of all of it leaves nothing to load)
  if (glIsEnabled(GL_SCISSOR_TEST)) sim_tiles_unloaded_ex(0);
  else if (sim_discarded_n) (void)sim_discarded_take();
  if (track_scratch_clears && current_draw_fb != 0 &&
      current_draw_fb != scratch_clear_ignore_fb && current_draw_fb != scratch_clear_ignore_fb2) {
    if (glIsEnabled(GL_SCISSOR_TEST)) {
      GLint box[4] = {0, 0, 0, 0};
      epoxy_glGetIntegerv(GL_SCISSOR_BOX, box);
      fb_scratch_clears_scissored++;
      if (box[2] > fb_scratch_clear_max_w) fb_scratch_clear_max_w = box[2];
      if (box[3] > fb_scratch_clear_max_h) fb_scratch_clear_max_h = box[3];
    } else {
      fb_scratch_clears_unscissored++;
    }
  }
  epoxy_glClear(mask);
}

#undef glBufferData
#define glBufferData checked_buffer_data
#undef glTexSubImage2D
#define glTexSubImage2D checked_tex_sub_image_2d
#undef glBindFramebuffer
#define glBindFramebuffer checked_bind_fb
#undef glBlitFramebuffer
#define glBlitFramebuffer checked_blit_fb
#undef glDrawArrays
#define glDrawArrays checked_draw_arrays
#undef glDrawArraysInstanced
#define glDrawArraysInstanced checked_draw_arrays_instanced
#undef glGetIntegerv
#define glGetIntegerv checked_get_integerv
#undef glDeleteTextures
#define glDeleteTextures checked_delete_textures
#undef glDeleteFramebuffers
#define glDeleteFramebuffers checked_delete_fbs
#undef glTexStorage2D
#define glTexStorage2D checked_tex_storage_2d
static void checked_atlas_copy(GLenum target, GLint level, GLint dx, GLint dy, GLint layer, GLint x, GLint y,
                               GLsizei width, GLsizei height) {
  atlas_copy_calls++;
  atlas_copy_texels += (size_t)width * height;
  epoxy_glCopyTexSubImage3D(target, level, dx, dy, layer, x, y, width, height);
}
#undef glCopyTexSubImage3D
#define glCopyTexSubImage3D checked_atlas_copy
#undef glTexStorage3D
#define glTexStorage3D checked_tex_storage_3d
#undef glGetError
#define glGetError checked_get_error
#undef glGetTexLevelParameteriv
#define glGetTexLevelParameteriv checked_tex_level
#undef glCheckFramebufferStatus
#define glCheckFramebufferStatus checked_check_fb_status
#undef glUniform4fv
#define glUniform4fv checked_uniform4fv
#undef glInvalidateFramebuffer
#define glInvalidateFramebuffer checked_invalidate_fb
#undef glClear
#define glClear checked_clear
#undef glViewport
#define glViewport checked_viewport
#undef glUniform4f
#define glUniform4f checked_uniform4f

// (fences made: the adaptive state's read back, ad_rb_finish, the only one gles_render.h makes)
static int fences_made;
static GLsync checked_fence_sync(GLenum cond, GLbitfield flags) {
  fences_made++;
  return epoxy_glFenceSync(cond, flags);
}
#undef glFenceSync
#define glFenceSync checked_fence_sync

// Force real driver failures: invalidate the shared glass VS or detach the target FS before linking.
enum { NO_FAULT, GLASS_VS, POST_LINK, PLAIN_LINK, LIQUID_LINK, RECT_LINK };
static int fault, persistent, injected, bad_uses, glass_compiles;
static GLuint bad_shader, bad_program, detach_fs;
static void checked_link_program(GLuint p) {
  if (detach_fs) {
    glDetachShader(p, detach_fs);
    detach_fs = 0;
    bad_program = p;
    injected++;
  }
  epoxy_glLinkProgram(p);
}

// GL can reuse a name as soon as its object is deleted.
static void checked_delete_shader(GLuint s) {
  epoxy_glDeleteShader(s);
  if (s == bad_shader) bad_shader = 0;
}
static void checked_delete_program(GLuint p) {
  epoxy_glDeleteProgram(p);
  if (p == bad_program) bad_program = 0;
}
#undef glDeleteShader
#define glDeleteShader checked_delete_shader
#undef glDeleteProgram
#define glDeleteProgram checked_delete_program

// (shaders compiled: a context set up compiles none, a frame only what it draws with, one from the binary cache none)
static int shader_compiles;
static void checked_compile_shader(GLuint s) {
  shader_compiles++;
  if (fault != NO_FAULT) {
    char src[65536];
    glGetShaderSource(s, sizeof src, NULL, src);
    int glass_vs = strstr(src, "#define MB_VS_ADAPTIVE 2") != NULL;
    int post_fs = strstr(src, "u_lv3") != NULL;
    int single = strstr(src, "#define ONE_KIND 13") != NULL;
    if (glass_vs || post_fs || single) glass_compiles++;
    if ((persistent || !injected) && ((fault == POST_LINK && post_fs) || (fault == LIQUID_LINK && single) ||
        (fault == PLAIN_LINK && single && strstr(src, "#define MB_HAS_DROPLET 0")) ||
         (fault == RECT_LINK && strstr(src, "o = (vec4(v_color.rgb, 1.0) * v_color.a) * a;")))) detach_fs = s;
    if (fault == GLASS_VS && glass_vs && !injected) {
      const char *invalid = "#version 300 es\n#error injected\n";
      glShaderSource(s, 1, &invalid, NULL);
      bad_shader = s;
      injected++;
    }
  }
  epoxy_glCompileShader(s);
}
static int use_program_calls;
static void checked_use_program(GLuint p) {
  use_program_calls++;
  if (p && fault != NO_FAULT) {
    GLint linked = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &linked);
    if (!linked || p == bad_program) bad_uses++;
  }
  epoxy_glUseProgram(p);
}
#undef glLinkProgram
#define glLinkProgram checked_link_program
#undef glUseProgram
#define glUseProgram checked_use_program
#undef glCompileShader
#define glCompileShader checked_compile_shader

// gles_render_test runs on an EGL GLES 3.0 context, whereas epoxy/gl.h omits GL_ES_VERSION_3_0;
// enable it here so the GLES3 glInvalidateFramebuffer paths in gles_render.h are exercised in CI.
#ifndef GL_ES_VERSION_3_0
#define GL_ES_VERSION_3_0 1
#endif
// Keep the glass-slot byte cap small in this software-llvmpipe test harness so the budget-reuse
// regression test saturates the cap quickly without rasterizing tens of megabytes of blur passes.
// (-DMB_GLASS_CACHE_MAX_BYTES=... for chat_scroll_profile's numbers at a phone's cap, 32 MB: no slot made anew a frame)
#ifndef MB_GLASS_CACHE_MAX_BYTES
#define MB_GLASS_CACHE_MAX_BYTES ((size_t)4 * 1024 * 1024)
#endif
// (the CPU's time counting the pixels of a frame timed by stage, said: gpu_stages)
#define MB_GS_COVER_TIMED 1
#define MB_GLES_TEST_HOOKS 1
#ifdef MB_TEST_GPU3D
#include <stdatomic.h>
static int sync3(int kind, int id, const void *request, ...);
#define MB_GL3D_SYNC sync3
#endif
#define MB_PROGS_AHEAD 1  // (as Android's host: here the test starts the threads itself)
#include "gles_render.h"
static unsigned test_progs_ahead_started;
static void progs_ahead_start(unsigned gen) {
  (void)gen;
  test_progs_ahead_started++;
}
#include "frame_mail.h"

// The test's native view (test_view_tid) as Android's host shows a tall page's (android_host.c view_parts_in): each
// instance's c2 made the part of its picture where it shows, as drawn (inst_patch_c2), fbuf left as it is.
static void view_parts_in(int tid, int32_t start, int32_t end) {
  if (!test_view_tid || tid != test_view_tid) return;
  if ((test_view_top == 0.0f && test_view_height == 1.0f) || test_view_height <= 0.0f) return;
  for (int32_t i = start; i < end; i++) {
    const float *c2 = fbuf + (size_t)i * MB_INST + 12;
    float in[4] = {c2[0], (c2[1] - test_view_top) / test_view_height, c2[2], c2[3] / test_view_height};
    inst_patch_c2(i, in);
  }
}

static void *test_gs_proc(const char *name) { return (void *)eglGetProcAddress(name); }
// (a driver whose timer has no bits: glGetQueryivEXT says 0)
static void test_gs_no_bits(GLenum target, GLenum pname, GLint *v) {
  (void)target, (void)pname;
  *v = 0;
}
static void *test_gs_proc_no_bits(const char *name) {
  if (!strcmp(name, "glGetQueryivEXT")) return (void *)test_gs_no_bits;
  return (void *)eglGetProcAddress(name);
}
// (the GPU's answers, said by the test: which queries are done, each 1 ms)
static GLuint test_gs_done_q;
// (what the done query's pass took, ns; UINT64_MAX: a driver's result gone wrong, as a negative one read unsigned)
static GLuint64 test_gs_ns = 1000000;
static void test_gs_avail(GLuint q, GLenum pname, GLuint *v) {
  (void)pname;
  *v = q == test_gs_done_q;
}
static void test_gs_result(GLuint q, GLenum pname, GLuint64 *v) {
  (void)pname;
  *v = q == test_gs_done_q ? test_gs_ns : 1000000;
}

static uint64_t fnv64(const unsigned char *p, size_t n);
// What the slot glass `tid` used last holds where its glass reads it (its blur's level, grab_map_uvc's, not what is
// past it: a slot made anew holds there what it held before), read as the context reads that framebuffer, hashed; 0:
// none.
static uint64_t slot_blur_hash(int tid) {
  const glass_slot *best = NULL;
  for (int i = 0; i < MB_GLASS_SLOTS; i++)
    if (slots[i].bt && slots[i].bfb && slots[i].tid == tid && (!best || slots[i].used > best->used)) best = &slots[i];
  if (!best || best->bw <= 0 || best->bh <= 0) return 0;
  float map[4], uvc[4];
  grab_map_uvc(&best->grab, best->bw, best->bh, map, uvc);
  int w = (int)(uvc[2] * (float)best->bw + 0.5f), h = (int)(uvc[3] * (float)best->bh + 0.5f);
  if (w <= 0 || h <= 0 || w > best->bw || h > best->bh) return 0;
  epoxy_glBindFramebuffer(GL_READ_FRAMEBUFFER, best->bfb);
  GLint fmt = GL_RGBA, type = GL_UNSIGNED_BYTE;
  if (best->bf != GL_RGBA8) {
    epoxy_glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_FORMAT, &fmt);
    epoxy_glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_TYPE, &type);
  }
  size_t texel = (fmt == GL_RGBA ? 4 : fmt == GL_RGB ? 3 : fmt == GL_RG ? 2 : 1) *
                 (type == GL_FLOAT ? 4 : type == GL_HALF_FLOAT ? 2 : 1);
  size_t n = (size_t)w * (size_t)h * texel;
  unsigned char *px = (unsigned char *)calloc(1, n);
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  epoxy_glReadPixels(0, 0, w, h, (GLenum)fmt, (GLenum)type, px);
  uint64_t hash = epoxy_glGetError() == GL_NO_ERROR ? fnv64(px, n) : 0;
  free(px);
  return hash;
}

static int chain_on_lv0(void) {
  return blur_chain && blur_chain->n > 0 && lv[0].fb && current_draw_fb == lv[0].fb;
}

int mb_atlas_pages_said;


static int failed;

#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

// The signed distance (points) of p from a box of half sides (hx, hy) about its middle, its corners r at the full
// smoothness corner.sl gives a radius with room (mb_corner_shape at s = 1: superellipse polynomial fit).
static double sq_sd(double px, double py, double hx, double hy, double r) {
  double R = fmin(r * 1.25, fmin(hx, hy));
  double qx = fabs(px) - hx + R, qy = fabs(py) - hy + R;
  double mx = fmax(qx, 0), my = fmax(qy, 0), l = sqrt(mx * mx + my * my);
  if (fmin(mx, my) <= 0) return l + fmin(fmax(qx, qy), 0) - R;
  double hi = fmax(mx, my), t = fmin(mx, my) / hi;
  double A = 1.0000098 + t * (-0.00106380035 + t * (0.0390446602 + t * (1.21491043 + t * (-1.49650831 + t * (1.90947795 + t * (-2.77580972 + t * (2.11536546 + t * -0.591224537)))))));
  double B = 1.00001404 + t * (-0.00136262193 + t * (0.039570688 + t * (0.648050719 + t * (-0.725922772 + t * (0.327888394 + t * (-0.914717465 + t * (1.13728689 + t * -0.403984265)))))));
  return hi * A - R * B;
}

static void rect_at(float *d, double x, double y, double w, double h, int kind, double r, double g, double b,
                    double tid, double cw, double ch) {
  memset(d, 0, MB_INST * sizeof(float));
  d[0] = x;
  d[1] = y;
  d[2] = w;
  d[3] = h;
  d[5] = kind;
  d[8] = r;
  d[9] = g;
  d[10] = b;
  d[11] = 1.0;
  d[18] = cw;
  d[19] = ch;
  d[20] = tid;
}

// Instance `d`'s clip (16..19) with corners' radii (24..27) made a rounded rect as scene.pion pushes one: that rect
// whole its rounded shape (60..63), its square cut that rect grown by a point (clip_aa_room).
static void round_clip_of(float *d) {
  for (int j = 0; j < 4; j++) d[60 + j] = d[16 + j];
  d[16] -= 1.0f; d[17] -= 1.0f; d[18] += 1.0f; d[19] += 1.0f;
}

static unsigned char *pixels_of_fb(GLuint fb) {
  unsigned char *px = (unsigned char *)malloc((size_t)fb_w * (size_t)fb_h * 4);
  epoxy_glBindFramebuffer(GL_READ_FRAMEBUFFER, fb);
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  glReadPixels(0, 0, fb_w, fb_h, GL_RGBA, GL_UNSIGNED_BYTE, px);
  return px;
}

static int max_pixel_diff(const unsigned char *a, const unsigned char *b, size_t nbytes) {
  int md = 0;
  for (size_t i = 0; i < nbytes; i++) {
    int d = (int)a[i] - (int)b[i];
    if (d < 0) d = -d;
    if (d > md) md = d;
  }
  return md;
}

static int surface_as_fresh(GLuint surface) {
  unsigned char *shown = pixels_of_fb(surface);
  glass_forget();
  draw_kept_read();
  unsigned char *fresh = pixels_of_fb(read_fb);
  epoxy_glBindFramebuffer(GL_FRAMEBUFFER, surface);
  current_draw_fb = surface;
  int same = memcmp(shown, fresh, (size_t)fb_w * (size_t)fb_h * 4) == 0;
  free(shown);
  free(fresh);
  return same;
}

static void reset_counters(GLuint fb) {
  inst_uploads = 0;
  inst_upload_bytes = 0;
  fb_blits = 0;
  fb_binds = 0;
  target_fb_resolves = 0;
  tracked_target_fb = fb;
  current_draw_fb = fb;
}

static int pass_cat(GLuint fb) {
  if (fb == 0 || fb == tracked_target_fb) return PC_TARGET;
  if (fb == canvas_fb || fb == canvas_fb2) return PC_CANVAS;
  if (fb == lv[0].fb) return PC_LV0;
  for (int j = 1; j < 5; j++)
    if (fb == lv[j].fb) return PC_LV;
  for (int i = 0; i < MB_GLASS_SLOTS; i++)
    if (fb == slots[i].bfb) return PC_SLOT;
  if (fb == ad_fb[0] || fb == ad_fb[1]) return PC_AD;
  if (fb == ad_peak_fb) return PC_AD_PEAK;
  for (int j = 0; j < 5; j++)
    if (fb == bl_py[j].fb) return PC_BL_PY;
  if (fb == veil_fb[0] || fb == veil_fb[1]) return PC_VEIL;
  return PC_OTHER;
}

static uint64_t fnv64(const unsigned char *p, size_t n) {
  uint64_t h = 1469598103934665603ull;
  for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
  return h;
}

static double now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

// --part=k/N: the test in named segments (main()'s blocks, surface_age_test's runs), each run by exactly one of N
// processes, which CI runs side by side on a runner's cores. Every process sets up its context and test framebuffer as
// main() does, runs its segments in main()'s order and ends with the same checks. A segment's weight is what it took
// on x86_64 Linux llvmpipe (LP_NUM_THREADS=0, GALLIVM_PERF=nopt, shader cache warm) in ms; program_recovery adds a
// CI partial-cache shader-rebuild allowance (measured 3360 ms warm, 75 total compiles in its shard vs 13-31 in others).
// It only balances the parts. Each segment passes alone (--part=k/SEG_COUNT runs the k-th by itself). No argument runs
// every segment, as before.
#define GLES_SEGS(X) \
  X(surface_thread, 0) \
  X(lazy_setup, 0) \
  X(five_capture, 488) \
  X(two_capture, 230) \
  X(block_merged, 1146) \
  X(block_lens, 861) \
  X(block_rotated, 13) \
  X(lookahead_chain, 2023) \
  X(plain_chain, 3113) \
  X(cut_chain, 1282) \
  X(parts_chain, 684) \
  X(lens_parts, 403) \
  X(unseen_glass, 161) \
  X(parts_whole, 110) \
  X(age_rotations, 2919) \
  X(age_many_buffers, 6664) \
  X(age_events, 1748) \
  X(age_typing, 6531) \
  X(age_unasked, 3989) \
  X(age_large_change, 3514) \
  X(surface_uncached, 1070) \
  X(block_native_view, 731) \
  X(direct_slot_blur, 220) \
  X(slot_pinning, 116) \
  X(partial_redraw, 30) \
  X(adaptive_polarity, 146) \
  X(ad_rb_windows, 1) \
  X(atlas_pages, 24) \
  X(tab_wide_dispersion, 771) \
  X(content_lens, 8) \
  X(android_sleep_trim, 20) \
  X(atlas_size_fallback, 12) \
  X(lazy_first_frame, 370) \
  X(bare_text_veil, 835) \
  X(wave_h5, 4419) \
  X(trim_gpu_error, 3) \
  X(rounded_clip_bands, 37) \
  X(bands_border, 252) \
  X(bands_shadow, 274) \
  X(lens_cull, 642) \
  X(gpu_stages, 528) \
  X(chat_scroll_profile, 1194) \
  X(under_floor, 742) \
  X(main_floor, 1979) \
  X(main_floor_shown_a, 5894) \
  X(main_floor_shown_b, 5979) \
  X(main_floor_shown_c, 4424) \
  X(main_floor_order, 7318) \
  X(shift_settling, 626) \
  X(shift_rest_guard, 19) \
  X(shift_adversarial, 99) \
  X(blur_fused, 109) \
  X(soft_edge_cut_round, 50) \
  X(prog_half, 1508) \
  X(shift_ground, 125) \
  X(shift_ground_reach, 21) \
  X(floor_reads, 0) \
  X(nav_exit_slide, 2478) \
  X(glass_overlay_damage, 291) \
  X(shape_atlas_quad, 1) \
  X(shape_kind11_gradient, 0) \
  X(plain_predicates, 3) \
  X(tiler_scroll_direct, 225) \
  X(scroll_shift_review, 115) \
  X(glass_topdown_height, 183) \
  X(shift_trim, 490) \
  X(fractional_floor, 113) \
  X(panel_floor_fold, 600) \
  X(scroll_density_1_0, 239) \
  X(scroll_density_2_0, 617) \
  X(scroll_density_3_0, 1018) \
  X(scroll_density_3_6_0, 1581) \
  X(scroll_density_2_1, 220) \
  X(scroll_density_3_1, 138) \
  X(scroll_density_3_6_1, 157) \
  X(vertex_attrib_budget, 80) \
  X(flat_either_vertex, 5) \
  X(inst_ring, 9) \
  X(blur_layer_clear_partial, 25) \
  X(lens_cull_own_box, 25) \
  X(program_recovery, 5200) \
  X(frame_mail_quiet, 0) \
  X(progs_ahead_gate, 231)

enum {
#define SEG_ID(name, ms) SEG_##name,
  GLES_SEGS(SEG_ID)
#undef SEG_ID
  SEG_COUNT
};
static const struct {
  const char *name;
  int ms;
} seg_info[SEG_COUNT] = {
#define SEG_INFO(name, ms) {#name, ms},
    GLES_SEGS(SEG_INFO)
#undef SEG_INFO
};
static int part_k, part_n = 1; // part_k == 0: every segment
static int seg_part[SEG_COUNT];
static int seg_next, seg_ran, seg_times;
static double seg_t0;

// The segments into n parts, heaviest first each to the part least loaded so far (fewest segments, then first, among
// equals; n <= SEG_COUNT: none is empty). A part runs its segments in main()'s order.
static void seg_plan(int n) {
  long load[SEG_COUNT + 1] = {0};
  int count[SEG_COUNT + 1] = {0}, done[SEG_COUNT] = {0};
  for (int left = SEG_COUNT; left > 0; left--) {
    int s = -1;
    for (int i = 0; i < SEG_COUNT; i++)
      if (!done[i] && (s < 0 || seg_info[i].ms > seg_info[s].ms)) s = i;
    int q = 1;
    for (int p = 2; p <= n; p++)
      if (load[p] < load[q] || (load[p] == load[q] && count[p] < count[q])) q = p;
    done[s] = 1;
    seg_part[s] = q;
    load[q] += seg_info[s].ms;
    count[q]++;
  }
}

// A whole number in decimal digits alone from `*p` up to `stop` ('\0': the end), at most `max`: its value, *p past it;
// -1 when there is none (a sign, a space, no digit, another character, too large).
static long parse_count(const char **p, char stop, long max) {
  const char *s = *p;
  long v = 0;
  if (*s < '0' || *s > '9') return -1;
  for (; *s >= '0' && *s <= '9'; s++) {
    v = v * 10 + (*s - '0');
    if (v > max) return -1;
  }
  if (*s != stop) return -1;
  *p = stop ? s + 1 : s;
  return v;
}

// --part=k/N (1 <= k <= N <= SEG_COUNT): 1, else 0
static int parse_part(const char *a, int *k, int *n) {
  if (strncmp(a, "--part=", 7) != 0) return 0;
  const char *p = a + 7;
  long kk = parse_count(&p, '/', SEG_COUNT), nn = kk < 0 ? -1 : parse_count(&p, '\0', SEG_COUNT);
  if (nn < 1 || kk < 1 || kk > nn) return 0;
  *k = (int)kk;
  *n = (int)nn;
  return 1;
}

// --list-parts=N (1 <= N <= SEG_COUNT): N, else 0
static int parse_list_parts(const char *a) {
  if (strncmp(a, "--list-parts=", 13) != 0) return 0;
  const char *p = a + 13;
  long n = parse_count(&p, '\0', SEG_COUNT);
  return n >= 1 ? (int)n : 0;
}

static int seg_enter(int id) {
  if (id != seg_next) {
    fprintf(stderr, "gles_render_test: segment %s reached out of order\n", seg_info[id].name);
    failed = 1;
  }
  seg_next = id + 1;
  if (part_k && seg_part[id] != part_k) return 0;
  seg_ran++;
  seg_t0 = now_ms();
  return 1;
}

static int seg_leave(int id) {
  if (seg_times) fprintf(stderr, "[seg] %s %.0f ms\n", seg_info[id].name, now_ms() - seg_t0);
  return 0;
}

#define SEG(name) SEG_AT(SEG_##name)

// (ad_rb_windows: what gl_ad_conv_beside was told, a host's keeper of the windows not in place)
static int beside_told, beside_wid, beside_slot;
static uint64_t beside_gen, beside_serial;
static void test_ad_conv_beside(int wid, uint64_t gen, int slot, uint64_t serial) {
  beside_told++;
  beside_wid = wid, beside_gen = gen, beside_slot = slot, beside_serial = serial;
}

// One adaptive read back made in a frame of window `wid` (instance `gen`), as of frame `serial`: slot 3 settled (its
// state the same before and after its update), slot 5 still easing, both tracked.
static void test_ad_rb_put(int i, int wid, uint64_t gen, uint64_t serial) {
  uint8_t px[MB_ADAPTIVE_MAX * 4 * 2];
  memset(px, 0, sizeof px);
  uint8_t *prev = px, *next = px + MB_ADAPTIVE_MAX * 4;
  prev[3 * 4 + 0] = next[3 * 4 + 0] = 10, prev[3 * 4 + 1] = next[3 * 4 + 1] = 20, prev[3 * 4 + 2] = next[3 * 4 + 2] = 30;
  prev[5 * 4 + 0] = 1, next[5 * 4 + 0] = 9;
  glBindBuffer(GL_PIXEL_PACK_BUFFER, ad_rb[i].pbo);
  glBufferSubData(GL_PIXEL_PACK_BUFFER, 0, sizeof px, px);
  glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
  ad_rb[i].fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
  ad_rb[i].mask = (1u << 3) | (1u << 5);
  ad_rb[i].serial = serial;
  ad_rb[i].wid = wid;
  ad_rb[i].gen = gen;
  glFinish();
}
// a segment by its id: one block run as consecutive segments, one each (a loop over SEG_x + i)
#define SEG_AT(id) for (int seg_id_ = (id), seg_on_ = seg_enter(seg_id_); seg_on_; seg_on_ = seg_leave(seg_id_))

static void liquid_at(float *d, double x, double y, double w, double h, double radius, double tid, double cw, double ch,
                      int dark) {
  rect_at(d, x, y, w, h, 6, dark ? 0.16 : 1.0, dark ? 0.16 : 1.0, dark ? 0.17 : 1.0, tid, cw, ch);
  d[4] = radius;
  d[6] = 1.15;
  d[7] = 1.2;
  d[11] = 0.404;
  d[12] = 0.25;
  d[13] = 10.0;
  d[14] = -1.0;
  d[21] = 20.0;
  d[22] = 0.06;
}

// A phone's chat scrolled (351 x 805 pt @3x, 1053 x 2415 px): 250 bubbles and lines of text, a progressive blur at
// the top and the foot the full width, two liquid glass capsules at the top, a liquid glass composer at the foot and a
// jump-to-the-foot capsule floating above it; one message an image under a blur layer (kinds 14, 15: a spoiler), where
// `spoiler`. `scroll`: how far the messages have moved up (pt). Returns the count.
#define CHAT_W 351.0
#define CHAT_H 805.0
#define CHAT_MAX 320
static int chat_scene(float *sc, double scroll, int dark, int spoiler) {
  int n = 0;
  const double W = CHAT_W, H = CHAT_H;
  const double bg = dark ? 0.0 : 1.0;
  (void)bg;
  // 50 messages: a bubble and 4 lines of text each (250 instances)
  double y = 120.0 - scroll;
  for (int m = 0; m < 50; m++) {
    int mine = (m % 3) == 1;
    double bw = 180.0 + (double)((m * 37) % 90), bh = 64.0 + (double)((m * 23) % 40);
    double bx = mine ? W - 12.0 - bw : 12.0;
    float *d = sc + n++ * MB_INST;
    if (mine) rect_at(d, bx, y, bw, bh, 0, 0.0, 0.48, 1.0, 0, W, H);
    else rect_at(d, bx, y, bw, bh, 0, dark ? 0.15 : 0.91, dark ? 0.15 : 0.91, dark ? 0.16 : 0.93, 0, W, H);
    d[4] = 18.0;
    for (int l = 0; l < 4; l++) {
      double lw = bw - 28.0 - (double)(((m + l) * 13) % 50);
      float *t = sc + n++ * MB_INST;
      double ink = mine ? 1.0 : (dark ? 0.92 : 0.08);
      rect_at(t, bx + 14.0, y + 10.0 + l * 12.5, lw, 9.0, 0, ink, ink, ink, 0, W, H);
      t[4] = 2.0;
    }
    if (m == 7 && spoiler) {
      float *bl = sc + n++ * MB_INST;
      rect_at(bl, bx + 14.0, y + 8.0, 140.0, 48.0, 14, 0, 0, 0, 0, W, H);
      bl[7] = 6.0;
      rect_at(sc + n++ * MB_INST, bx + 18.0, y + 12.0, 60.0, 40.0, 0, 0.95, 0.55, 0.1, 0, W, H);
      rect_at(sc + n++ * MB_INST, bx + 84.0, y + 16.0, 64.0, 30.0, 0, 0.1, 0.6, 0.35, 0, W, H);
      rect_at(sc + n++ * MB_INST, bx + 14.0, y + 8.0, 140.0, 48.0, 15, 0, 0, 0, 0, W, H);
    }
    y += bh + 10.0;
  }
  // top scroll edge: progressive blur the full width
  float *d = sc + n++ * MB_INST;
  rect_at(d, 0, 0, W, 110, 5, dark ? 0.0 : 0.96, dark ? 0.0 : 0.96, dark ? 0.0 : 0.97, -40, W, H);
  d[6] = 1.0;
  d[7] = 8.5;
  d[11] = 0.0;
  d[15] = 1.0;
  d[22] = -1.0;
  d[54] = 110.0;
  d[55] = 66.0;
  // two glass capsules at the top: back button, trailing pill group (each with its icon on it)
  liquid_at(sc + n++ * MB_INST, 16, 54, 44, 44, 22, -41, W, H, dark);
  rect_at(sc + n++ * MB_INST, 30, 68, 16, 16, 0, dark ? 0.9 : 0.1, dark ? 0.9 : 0.1, dark ? 0.9 : 0.1, 0, W, H);
  liquid_at(sc + n++ * MB_INST, 247, 54, 88, 44, 22, -42, W, H, dark);
  rect_at(sc + n++ * MB_INST, 262, 68, 16, 16, 0, dark ? 0.9 : 0.1, dark ? 0.9 : 0.1, dark ? 0.9 : 0.1, 0, W, H);
  rect_at(sc + n++ * MB_INST, 304, 68, 16, 16, 0, dark ? 0.9 : 0.1, dark ? 0.9 : 0.1, dark ? 0.9 : 0.1, 0, W, H);
  // foot scroll edge: progressive blur the full width
  d = sc + n++ * MB_INST;
  rect_at(d, 0, H - 120, W, 120, 5, dark ? 0.0 : 0.96, dark ? 0.0 : 0.96, dark ? 0.0 : 0.97, -43, W, H);
  d[6] = 1.0;
  d[7] = 8.5;
  d[11] = 0.0;
  d[15] = 1.0;
  d[22] = -1.0;
  d[52] = H - 120;
  d[53] = 64.0;
  // jump-to-the-foot capsule floating above the composer, then the composer and what is on it
  liquid_at(sc + n++ * MB_INST, 155, H - 150, 40, 40, 20, -44, W, H, dark);
  rect_at(sc + n++ * MB_INST, 167, H - 138, 16, 16, 0, dark ? 0.9 : 0.1, dark ? 0.9 : 0.1, dark ? 0.9 : 0.1, 0, W, H);
  liquid_at(sc + n++ * MB_INST, 12, H - 92, 327, 48, 24, -45, W, H, dark);
  rect_at(sc + n++ * MB_INST, 32, H - 76, 140, 14, 0, 0.55, 0.55, 0.58, 0, W, H);
  rect_at(sc + n++ * MB_INST, 299, H - 84, 32, 32, 0, 0.0, 0.48, 1.0, 0, W, H);
  return n;
}

// A page's bars over its scroll edges (150 x 300 pt), for the lookahead chain: rows of content moved up by `scroll`; a
// progressive blur the full width at the top, a liquid capsule (adaptive, its icon on it) reaching past the blur's
// edge, and a frosted panel beside it; a progressive blur at the foot, a liquid capsule on it, and a composer (merged
// liquid, two instances) right under that capsule (its capture reaching the capsule). `words`: words drawn between the
// top blur and its capsule, in the capsule's capture (drawn in its chain too).
static void chain_progressive_at(float *d, double y, double h, int top, double tid, int dark) {
  rect_at(d, 0, y, 150, h, 5, dark ? 0.0 : 0.96, dark ? 0.0 : 0.96, dark ? 0.0 : 0.97, tid, 150.0, 300.0);
  d[6] = 1.0;
  d[7] = 8.5;
  d[11] = 0.0;
  d[15] = 1.0;
  d[22] = -1.0;
  if (top) {
    d[54] = y + h;
    d[55] = h * 0.6;
  } else {
    d[52] = y;
    d[53] = h * 0.6;
  }
}

static int chain_scene(float *sc, double scroll, int dark, int words) {
  int n = 0;
  for (int i = 0; i < 14; i++) {
    double y = 6.0 + i * 26.0 - scroll;
    rect_at(sc + n++ * MB_INST, 6 + (i % 3) * 8, y, 120 - (i % 4) * 10, 20, 0, 0.2 + 0.05 * (i % 5),
            0.45 + 0.04 * (i % 7), 0.85 - 0.05 * (i % 6), 0, 150.0, 300.0);
    sc[(n - 1) * MB_INST + 4] = 6.0;
    rect_at(sc + n++ * MB_INST, 14 + (i % 3) * 8, y + 7, 70, 6, 0, dark ? 0.95 : 0.05, dark ? 0.95 : 0.05,
            dark ? 0.95 : 0.05, 0, 150.0, 300.0);
  }
  chain_progressive_at(sc + n++ * MB_INST, 0, 50, 1, -20, dark);
  double ink = dark ? 0.9 : 0.1;
  if (words) rect_at(sc + n++ * MB_INST, 20, 52, 60, 8, 0, ink, ink, ink, 0, 150.0, 300.0);
  liquid_at(sc + n++ * MB_INST, 10, 34, 52, 30, 15, -21, 150.0, 300.0, dark);
  rect_at(sc + n++ * MB_INST, 28, 42, 14, 14, 0, ink, ink, ink, 0, 150.0, 300.0);
  float *fr = sc + n++ * MB_INST;
  rect_at(fr, 92, 10, 50, 30, 5, dark ? 0.1 : 0.98, dark ? 0.1 : 0.98, dark ? 0.12 : 0.98, -22, 150.0, 300.0);
  fr[4] = 10.0;
  fr[6] = 1.6;
  fr[7] = 6.0;
  fr[11] = 0.35;
  chain_progressive_at(sc + n++ * MB_INST, 236, 64, 0, -23, dark);
  liquid_at(sc + n++ * MB_INST, 55, 214, 40, 30, 15, -24, 150.0, 300.0, dark);
  liquid_at(sc + n++ * MB_INST, 8, 254, 96, 36, 18, -25, 150.0, 300.0, dark);
  sc[(n - 1) * MB_INST + 23] = 6.0;
  liquid_at(sc + n++ * MB_INST, 108, 254, 36, 36, 18, -25, 150.0, 300.0, dark);
  sc[(n - 1) * MB_INST + 23] = 6.0;
  return n;
}

// A page's bars over its scroll edges (150 x 300 pt) with what a real page draws between its glass, for the lookahead
// chain of other instances: the rows moved up by `scroll`; at the top a progressive blur, a capsule (liquid, adaptive)
// with its shadow under it (kind 2), an icon inked by what is behind it (slot 23 below 0: ad_sample_ink) and a mark
// turned 30 degrees, then a second capsule whose capture reaches all of them; at the foot a progressive blur, a
// jump-to-the-foot capsule with its shadow and inked arrow, and a composer (merged liquid) under it, its text on it.
// `variant`, what keeps the second capsule's capture out of the chain (the same frames): 1 a later adaptive capsule
// whose state the icon's ink can read, 2 an image with no texture yet, 3 bare adaptive words, 4 a lens, 5 a blur
// layer, 6 more runs than a chain holds (gl_batch_split_kinds on); 0 none; 7 none, more of the first capsule's
// capture (a second capsule of its id) after its icon, drawn in the chain with it. A sheet under the second capsule,
// large and opaque, drawn in strips (draw_banded) in the chain.
static int plain_chain_scene(float *sc, double scroll, int dark, int variant) {
  int n = 0;
  const double W = 150.0, H = 300.0;
  for (int i = 0; i < 14; i++) {
    double y = 6.0 + i * 26.0 - scroll;
    rect_at(sc + n++ * MB_INST, 6 + (i % 3) * 8, y, 120 - (i % 4) * 10, 20, 0, 0.2 + 0.05 * (i % 5),
            0.45 + 0.04 * (i % 7), 0.85 - 0.05 * (i % 6), 0, W, H);
    sc[(n - 1) * MB_INST + 4] = 6.0;
    rect_at(sc + n++ * MB_INST, 14 + (i % 3) * 8, y + 7, 70, 6, 0, dark ? 0.95 : 0.05, dark ? 0.95 : 0.05,
            dark ? 0.95 : 0.05, 0, W, H);
  }
  double ink = dark ? 0.9 : 0.1;
  chain_progressive_at(sc + n++ * MB_INST, 0, 50, 1, -20, dark);
  // the first capsule's shadow, the capsule, its inked icon, a plain mark, one turned
  float *sh = sc + n++ * MB_INST;
  rect_at(sh, 10, 36, 52, 30, 2, 0, 0, 0, 0, W, H);
  sh[4] = 15.0;
  sh[7] = 4.0;
  sh[11] = 0.18;
  sh[12] = 1.0;
  sh[13] = 2.0;
  liquid_at(sc + n++ * MB_INST, 10, 34, 52, 30, 15, -21, W, H, dark);
  float *ic = sc + n++ * MB_INST;
  rect_at(ic, 28, 42, 14, 14, 0, ink, ink, ink, 0, W, H);
  ic[4] = 3.0;
  ic[21] = 36.0;
  ic[22] = 49.0;
  ic[23] = -14.0;
  rect_at(sc + n++ * MB_INST, 46, 46, 8, 6, 0, ink, ink, ink, 0, W, H);
  float *tu = sc + n++ * MB_INST;
  rect_at(tu, 58, 40, 10, 10, 0, 0.9, 0.3, 0.2, 0, W, H);
  tu[32] = 0.8660254f;
  tu[33] = 0.5f;
  tu[34] = 63.0f;
  tu[35] = 45.0f;
  float *sheet = sc + n++ * MB_INST;
  rect_at(sheet, 0, 64, 150, 170, 0, dark ? 0.12 : 0.93, dark ? 0.12 : 0.93, dark ? 0.13 : 0.94, 0, W, H);
  sheet[4] = 10.0;
  if (variant == 7) liquid_at(sc + n++ * MB_INST, 44, 40, 16, 16, 8, -21, W, H, dark);
  if (variant == 2) rect_at(sc + n++ * MB_INST, 50, 54, 12, 12, 4, 1, 1, 1, 7, W, H);
  if (variant == 3) {
    float *bw = sc + n++ * MB_INST;
    rect_at(bw, 44, 56, 20, 8, 7, ink, ink, ink, 0, W, H);
    bw[21] = 54.0;
    bw[22] = 60.0;
    bw[23] = -3.0;
  }
  if (variant == 4) {
    float *ln = sc + n++ * MB_INST;
    rect_at(ln, 40, 50, 24, 16, 8, 1, 1, 1, 0, W, H);
    ln[4] = 8.0;
    ln[7] = 2.0;
    ln[11] = 1.0;
    ln[12] = 1.0;
    rect_at(sc + n++ * MB_INST, 44, 54, 12, 8, 0, 0.9, 0.5, 0.1, 0, W, H);
  }
  if (variant == 5) {
    float *bl = sc + n++ * MB_INST;
    rect_at(bl, 44, 52, 20, 12, 14, 0, 0, 0, 0, W, H);
    bl[7] = 3.0;
    rect_at(sc + n++ * MB_INST, 46, 54, 14, 8, 0, 0.9, 0.5, 0.1, 0, W, H);
    rect_at(sc + n++ * MB_INST, 44, 52, 20, 12, 15, 0, 0, 0, 0, W, H);
  }
  if (variant == 6) {
    for (int i = 0; i < 100; i++) {
      float *d = sc + n++ * MB_INST;
      rect_at(d, 40 + (i % 10) * 2.0, 50 + (i / 10) * 1.5, 1.5, 1.2, (i % 2) ? 2 : 0, 0.3, 0.6, 0.9, 0, W, H);
      d[11] = 0.5;
    }
  }
  liquid_at(sc + n++ * MB_INST, 66, 30, 40, 30, 15, -22, W, H, dark);
  if (variant == 1) liquid_at(sc + n++ * MB_INST, 22, 40, 28, 18, 9, -26, W, H, dark);
  // the foot: blur, the jump capsule's shadow, it, its inked arrow, the composer and its text
  chain_progressive_at(sc + n++ * MB_INST, 236, 64, 0, -23, dark);
  sh = sc + n++ * MB_INST;
  rect_at(sh, 55, 216, 40, 30, 2, 0, 0, 0, 0, W, H);
  sh[4] = 15.0;
  sh[7] = 3.0;
  sh[11] = 0.15;
  sh[12] = 1.0;
  sh[13] = 2.0;
  liquid_at(sc + n++ * MB_INST, 55, 214, 40, 30, 15, -24, W, H, dark);
  ic = sc + n++ * MB_INST;
  rect_at(ic, 70, 223, 10, 12, 0, ink, ink, ink, 0, W, H);
  ic[4] = 2.0;
  ic[21] = 75.0;
  ic[22] = 229.0;
  ic[23] = -10.0;
  liquid_at(sc + n++ * MB_INST, 8, 254, 96, 36, 18, -25, W, H, dark);
  sc[(n - 1) * MB_INST + 23] = 6.0;
  liquid_at(sc + n++ * MB_INST, 108, 254, 36, 36, 18, -25, W, H, dark);
  sc[(n - 1) * MB_INST + 23] = 6.0;
  rect_at(sc + n++ * MB_INST, 20, 266, 60, 10, 0, 0.55, 0.55, 0.58, 0, W, H);
  return n;
}

// plain_chain_scene (variant 0) for 4f': where a part's edge is to cross the second capsule's capture (`crossing`),
// that capsule frosted with a wide blur (8 pt) instead, so what its capture holds out of the part (the frame before
// there: the progressive blur, that capsule itself) reaches the pixels it draws within the part.
static int cut_chain_scene(float *sc, int dark, int crossing) {
  int n = plain_chain_scene(sc, 0.0, dark, 0);
  for (int i = 0; crossing && i < n; i++) {
    float *d = sc + (size_t)i * MB_INST;
    if (d[20] != -22.0f) continue;
    d[5] = 5.0f;
    d[4] = 10.0f;
    d[6] = 1.6f;
    d[7] = 8.0f;
    d[11] = 0.35f;
    d[14] = 0.0f;
    d[21] = d[22] = 0.0f;
  }
  return n;
}

// A chat scrolled under its bars (150 x 300 pt), as a phone's partial frame draws it: rows (`tint` the second's and the
// second to last's colour), at the foot a composer (liquid, -1) with its shadow; at the top a sheet (large, opaque,
// drawn in strips), a capsule's shadow and the capsule (liquid, -2), whose capture they reach; a scroll bar's thumb
// at `bar_y`.
static int parts_scene(float *sc, int dark, double tint, double bar_y) {
  int n = 0;
  const double W = 150.0, H = 300.0;
  for (int i = 0; i < 12; i++) {
    double y = 4.0 + i * 25.0;
    double rr = (i == 1 || i == 10) ? tint : 0.2 + 0.05 * (i % 5);
    rect_at(sc + n++ * MB_INST, 6 + (i % 3) * 8, y, 120 - (i % 4) * 10, 20, 0, rr, 0.45 + 0.04 * (i % 7),
            0.85 - 0.05 * (i % 6), 0, W, H);
    sc[(n - 1) * MB_INST + 4] = 6.0;
  }
  float *sh = sc + n++ * MB_INST;
  rect_at(sh, 10, 252, 130, 36, 2, 0, 0, 0, 0, W, H);
  sh[4] = 18.0;
  sh[7] = 4.0;
  sh[11] = 0.18;
  sh[13] = 2.0;
  liquid_at(sc + n++ * MB_INST, 10, 250, 130, 36, 18, -1, W, H, dark);
  sc[(n - 1) * MB_INST + 23] = 6.0;
  float *sheet = sc + n++ * MB_INST;
  rect_at(sheet, 0, 0, 150, 80, 0, dark ? 0.12 : 0.93, dark ? 0.12 : 0.93, dark ? 0.13 : 0.94, 0, W, H);
  sheet[4] = 10.0;
  sh = sc + n++ * MB_INST;
  rect_at(sh, 40, 14, 70, 30, 2, 0, 0, 0, 0, W, H);
  sh[4] = 15.0;
  sh[7] = 4.0;
  sh[11] = 0.18;
  sh[13] = 2.0;
  liquid_at(sc + n++ * MB_INST, 40, 12, 70, 30, 15, -2, W, H, dark);
  rect_at(sc + n++ * MB_INST, 146, bar_y, 3, 40, 0, 0.5, 0.5, 0.5, 0, W, H);
  sc[(n - 1) * MB_INST + 4] = 1.5;
  return n;
}

// parts_scene with a content lens (kind 8, blur 2 pt, its two children drawn into its levels and blurred, the same
// each frame) over it last, as a bottom bar's glass capsule: `variant` 0 in the middle of the page, out of the parts
// 4f''' draws (the bands of rows 1 and 10, each closed over the capture of the glass it meets, and the scroll bar's
// track); 1 on the right, across the lower part and the track; 2 as 1, turned (slots 32..35: never culled, so in all three); 3 as 1, an icon inked by what is
// behind it (slot 23 below 0) after it, in the upper band, which keeps the lens drawn there too (its backdrop's map
// read).
static int lens_parts_scene(float *sc, int dark, double tint, double bar_y, int variant) {
  const double W = 150.0, H = 300.0;
  int n = parts_scene(sc, dark, tint, bar_y);
  double lx = variant == 0 ? 30.0 : 96.0, ly = variant == 0 ? 120.0 : 190.0;
  float *ln = sc + n++ * MB_INST;
  rect_at(ln, lx, ly, 50, 40, 8, 1, 1, 1, 0, W, H);
  ln[4] = 14.0;
  ln[6] = 1.1;
  ln[7] = 2.0;
  ln[11] = 1.0;
  ln[12] = 2.0;
  ln[14] = 4.0;
  if (variant == 2) {
    ln[32] = 0.9659258f;
    ln[33] = 0.2588190f;
    ln[34] = (float)(lx + 25.0);
    ln[35] = (float)(ly + 20.0);
  }
  rect_at(sc + n++ * MB_INST, lx + 4, ly + 6, 36, 14, 0, 0.9, 0.35, 0.15, 0, W, H);
  sc[(n - 1) * MB_INST + 4] = 4.0;
  rect_at(sc + n++ * MB_INST, lx + 18, ly + 24, 30, 10, 0, 0.1, 0.6, 0.3, 0, W, H);
  if (variant == 3) {
    double ink = dark ? 0.9 : 0.1;
    float *ic = sc + n++ * MB_INST;
    rect_at(ic, 60, 33, 12, 12, 0, ink, ink, ink, 0, W, H);
    ic[4] = 3.0;
    ic[21] = 66.0;
    ic[22] = 39.0;
    ic[23] = -12.0;
  }
  return n;
}

// Render passes of the frame just drawn as gs counts them (gl_bind_fb: one a change of stage, gs_stage_of), from
// bind_log; and how many of them drew into a lens's levels (Pass 1, lens_lv[0]).
static int bind_log_stage_passes(int *lens_pass1) {
  int passes = 0, cur = -1;
  *lens_pass1 = 0;
  for (int i = 0; i < bind_log_n; i++) {
    if (bind_log[i][0] == GL_READ_FRAMEBUFFER) continue;
    GLuint fb = bind_log[i][1];
    if (lens_lv[0].fb && fb == lens_lv[0].fb && (i == 0 || bind_log[i - 1][1] != fb)) (*lens_pass1)++;
    int st = gs_stage_of(fb);
    if (st != cur) passes++;
    cur = st;
  }
  return passes;
}

typedef struct {
  int frames, fb_binds, fb_blits, resolves, blurs, batched, chained, status_checks, invalidates, draws, programs;
  int ops[PC_N][PO_N];
  double px[PC_N];
  int post_draws[PC_N];
  double ms;
} chat_stats;

static void chat_stats_begin(GLuint target) {
  reset_counters(target);
  fb_status_checks = 0;
  fb_invalidates = 0;
  plain_draws = 0;
  instanced_draws = 0;
  use_program_calls = 0;
  lookahead_batched = 0;
  lookahead_chained = 0;
  memset(pass_ops, 0, sizeof pass_ops);
  memset(pass_px, 0, sizeof pass_px);
  memset(pass_post_draws, 0, sizeof pass_post_draws);
  pass_pending = 0;
  pass_ops_on = 1;
}

static void chat_stats_end(chat_stats *st, int frames, int blurs0, double ms) {
  pass_ops_on = 0;
  st->frames = frames;
  st->fb_binds = fb_binds;
  st->fb_blits = fb_blits;
  st->resolves = target_fb_resolves;
  st->blurs = blurs_made - blurs0;
  st->batched = lookahead_batched;
  st->chained = lookahead_chained;
  st->status_checks = fb_status_checks;
  st->invalidates = fb_invalidates;
  st->draws = plain_draws + instanced_draws;
  st->programs = use_program_calls;
  memcpy(st->ops, pass_ops, sizeof pass_ops);
  memcpy(st->px, pass_px, sizeof pass_px);
  memcpy(st->post_draws, pass_post_draws, sizeof pass_post_draws);
  st->ms = ms;
}

static void chat_stats_print(const char *label, const chat_stats *st, double target_mb) {
  double f = st->frames > 0 ? (double)st->frames : 1.0;
  int target_passes = 0;
  for (int o = 0; o < PO_N; o++) target_passes += st->ops[PC_TARGET][o];
  printf("gles_render_test: chat_profile %s frames=%d per-frame: fb_binds=%.1f fb_blits=%.1f target_fb_resolves=%.1f "
         "blurs_made=%.1f lookahead_batched=%.1f lookahead_chained=%.1f glCheckFramebufferStatus=%.1f invalidates=%.1f "
         "draws=%.1f glUseProgram=%.1f ms=%.2f\n",
         label, st->frames, st->fb_binds / f, st->fb_blits / f, st->resolves / f, st->blurs / f, st->batched / f,
         st->chained / f, st->status_checks / f, st->invalidates / f, st->draws / f, st->programs / f, st->ms / f);
  // (what a tiler moves of the target whole a frame: each pass after the first loads it, each pass stores it)
  printf("gles_render_test: chat_profile %s per-frame: target passes=%.1f loads=%.1f full-screen traffic=%.1f MB "
         "(%.2f MB each)\n",
         label, target_passes / f, st->ops[PC_TARGET][PO_LOAD] / f,
         (target_passes + st->ops[PC_TARGET][PO_LOAD]) / f * target_mb, target_mb);
  for (int c = 0; c < PC_N; c++) {
    int tot = 0;
    for (int o = 0; o < PO_N; o++) tot += st->ops[c][o];
    if (!tot) continue;
    printf("gles_render_test: chat_profile %s   passes[%s]=%.1f load=%.1f discard=%.1f clear_full=%.1f "
           "clear_part=%.1f post_draws=%.1f post+blit_px=%.0fk\n",
           label, pc_names[c], tot / f, st->ops[c][PO_LOAD] / f, st->ops[c][PO_DISCARD] / f,
           st->ops[c][PO_CLEAR_FULL] / f, st->ops[c][PO_CLEAR_PART] / f, st->post_draws[c] / f, st->px[c] / f / 1000.0);
  }
}


// A page of a phone's nav stack at x = ox, cut to [cx0, cx1] across (the window, or the strip a covered page shows while
// the page over it slides: nav_view.pion's nav_clips), its glass's capture ids from *tid down (each frame numbers its
// captures in the order they are drawn). home: the root page (a list of rows, a progressive blur and a title capsule at
// the top, a progressive blur and a tab bar of liquid glass at the foot); else a chat (the messages of chat_scene, its
// bars). Each page an opaque ground of its own first.
static void nav_page_clip(float *d, double cx0, double cx1) {
  d[16] = (float)cx0;
  d[18] = (float)cx1;
}

static int nav_page(float *sc, int n, int home, double ox, double cx0, double cx1, int *tid, int dark) {
  const double W = CHAT_W, H = CHAT_H;
  int n0 = n;
  float *d = sc + n++ * MB_INST;
  rect_at(d, ox, 0, W, H, 0, dark ? 0.0 : 1.0, dark ? 0.0 : 1.0, dark ? 0.0 : 1.0, 0, W, H);
  if (home) {
    for (int r = 0; r < 14; r++) {
      double y = 96.0 + r * 58.0;
      d = sc + n++ * MB_INST;
      rect_at(d, ox + 16, y, W - 32, 50, 0, dark ? 0.12 : 0.95, dark ? 0.12 : 0.95, dark ? 0.13 : 0.96, 0, W, H);
      d[4] = 12.0;
      d = sc + n++ * MB_INST;
      rect_at(d, ox + 26, y + 9, 32, 32, 0, 0.2 + 0.05 * (r % 5), 0.5, 0.9 - 0.06 * (r % 7), 0, W, H);
      d[4] = 16.0;
      double ink = dark ? 0.92 : 0.08;
      rect_at(sc + n++ * MB_INST, ox + 70, y + 11, 120 + (r * 17) % 90, 10, 0, ink, ink, ink, 0, W, H);
      rect_at(sc + n++ * MB_INST, ox + 70, y + 29, 80 + (r * 29) % 120, 8, 0, 0.55, 0.55, 0.58, 0, W, H);
    }
    d = sc + n++ * MB_INST;
    rect_at(d, ox, 0, W, 110, 5, dark ? 0.0 : 0.96, dark ? 0.0 : 0.96, dark ? 0.0 : 0.97, (*tid)--, W, H);
    d[6] = 1.0; d[7] = 8.5; d[11] = 0.0; d[15] = 1.0; d[22] = -1.0; d[54] = 110.0; d[55] = 66.0;
    liquid_at(sc + n++ * MB_INST, ox + 16, 54, 132, 44, 22, (*tid)--, W, H, dark);
    rect_at(sc + n++ * MB_INST, ox + 34, 70, 96, 12, 0, dark ? 0.9 : 0.1, dark ? 0.9 : 0.1, dark ? 0.9 : 0.1, 0, W, H);
    d = sc + n++ * MB_INST;
    rect_at(d, ox, H - 120, W, 120, 5, dark ? 0.0 : 0.96, dark ? 0.0 : 0.96, dark ? 0.0 : 0.97, (*tid)--, W, H);
    d[6] = 1.0; d[7] = 8.5; d[11] = 0.0; d[15] = 1.0; d[22] = -1.0; d[52] = H - 120; d[53] = 64.0;
    liquid_at(sc + n++ * MB_INST, ox + 16, H - 84, W - 32, 62, 31, (*tid)--, W, H, dark);
    for (int t = 0; t < 4; t++)
      rect_at(sc + n++ * MB_INST, ox + 50 + t * 76, H - 66, 24, 24, 0, t == 0 ? 0.0 : 0.5, t == 0 ? 0.48 : 0.5,
              t == 0 ? 1.0 : 0.52, 0, W, H);
  } else {
    static float msg[CHAT_MAX * MB_INST];
    int mn = chat_scene(msg, 0.0, dark, 1);
    for (int i = 0; i < mn; i++) {
      d = sc + n++ * MB_INST;
      memcpy(d, msg + (size_t)i * MB_INST, MB_INST * sizeof(float));
      d[0] += (float)ox;
      if (d[20] < 0.0f) d[20] = (float)(*tid - (int)(-40.0f - d[20] + 0.5f));
    }
    *tid -= 6;
  }
  for (int i = n0; i < n; i++) nav_page_clip(sc + (size_t)i * MB_INST, cx0, cx1);
  return n;
}

// The exit of a chat (NavTransition::layered: the chat sliding out to the right, the root page under it coming in from
// 28% to the left, dimmed and cut to the strip it shows; the chat's edge a hairline): p 0 the chat in place, 1 gone.
// p < 0: the root page alone; p > 1: the chat alone (each at rest).
// (CHAT_MAX instances at most a page: 2 * CHAT_MAX a frame)
static int nav_exit_scene(float *sc, double p, int dark, double snap) {
  const double W = CHAT_W, H = CHAT_H;
  int n = 0, tid = -1;
  if (p < 0.0) return nav_page(sc, 0, 1, 0.0, 0.0, W, &tid, dark);
  if (p > 1.0) return nav_page(sc, 0, 0, 0.0, 0.0, W, &tid, dark);
  double cx = p * W, hx = -(1.0 - p) * 0.28 * W;
  // (snap > 0: where each page is put on the device's pixels, snap of them a point)
  if (snap > 0.0) {
    cx = round(cx * snap) / snap;
    hx = round(hx * snap) / snap;
  }
  int h0 = n;
  n = nav_page(sc, n, 1, hx, 0.0, cx, &tid, dark);
  (void)h0;
  // (the root page's scrim, drawn over what it holds)
  float *d = sc + n++ * MB_INST;
  rect_at(d, hx, 0, W, H, 0, 0, 0, 0, 0, W, H);
  d[11] = (float)(0.12 * (1.0 - p));
  nav_page_clip(d, 0.0, cx);
  n = nav_page(sc, n, 0, cx, cx, W, &tid, dark);
  d = sc + n++ * MB_INST;
  rect_at(d, cx, 0, 1.0, H, 0, 0, 0, 0, 0, W, H);
  d[11] = (float)(0.08 * (1.0 - p));
  nav_page_clip(d, cx, W);
  return n;
}


// One run of the chat's exit (nav_exit_scene: the root page at rest, the chat at rest, then SLIDE frames of it sliding
// out), on framebuffer `fb` of pw x ph, glass shown moved as `shift` says (-1: never, glass_shift_off; else
// glass_shift_mode). Each slide frame's blurs, captures shown moved and target resolves added up in `st`; each frame
// kept (`keep`) or compared with what is kept there (`cmp`): how many bytes differ, and the most, away from where a
// capture's edge moves (30 pt from the window's left and right edges and from the chat's) and in those bands.
// (and the root page at rest again after, its last frame: NAV_FRAMES - 1)
enum { NAV_REST = 2, NAV_SLIDE = 12, NAV_FRAMES = 2 * NAV_REST + NAV_SLIDE + 1 };
typedef struct {
  int blurs, hits, resolves, rest_blurs[2], end_hits, end_diff;
  double ms;
  long all_bytes, mid_bytes, edge_bytes;
  int mid_max, edge_max;
  double mid_sum;
} nav_stats;

static void nav_exit_run(GLuint fb, int pw, int ph, double scale, int shift, double snap, unsigned char **keep,
                         unsigned char *const *cmp, nav_stats *st, const char *label) {
  static float sc[2 * CHAT_MAX * MB_INST];
  size_t bytes = (size_t)pw * ph * 4;
  memset(st, 0, sizeof *st);
  offscreen = 0;
  fb_w = pw;
  fb_h = ph;
  cur_w = CHAT_W;
  cur_h = CHAT_H;
  cur_scale = scale;
  target_fb = fb;
  glass_free();
  gl_adaptive_reset();
  mb_render_trim();
  dirty_told = dirty_whole = dirty_n = 0;
  glass_shift_off = shift < 0;
  glass_shift_mode = shift < 0 ? MB_SHIFT_TEXELS : shift;
  // (adaptive ink eased by a frame's time, the same in each run)
  gl_set_fixed_dt(1.0 / 120.0);
  for (int fi = 0; fi < NAV_FRAMES; fi++) {
    double p, cx = 0.0;
    int end = fi == NAV_FRAMES - 1;
    int slide = fi >= 2 * NAV_REST && !end;
    if (fi < NAV_REST || end) p = -1.0;
    else if (!slide) p = 2.0;
    else {
      double t = (double)(fi - 2 * NAV_REST + 1) / (double)(NAV_SLIDE + 1);
      p = 1.0 - (1.0 - t) * (1.0 - t) * (1.0 - t);
      cx = p * CHAT_W;
      if (snap > 0.0) cx = round(cx * snap) / snap;
    }
    int n = nav_exit_scene(sc, p, 1, snap);
    CHECK(n <= 2 * CHAT_MAX);
    gl_dirty_add(0, 0, CHAT_W, CHAT_H);
    reset_counters(fb);
    int b0 = blurs_made, h0 = glass_shift_hits;
    current_draw_fb = (GLuint)-1;
    double t0 = now_ms();
    gl_present(sc, n, 0.0, 0.0, 0.0);
    glFinish();
    if (slide) {
      st->ms += now_ms() - t0;
      st->blurs += blurs_made - b0;
      st->hits += glass_shift_hits - h0;
      st->resolves += target_fb_resolves;
    } else if (fi == 0 || fi == NAV_REST) {
      st->rest_blurs[fi == 0 ? 0 : 1] = blurs_made - b0;
    } else if (end) {
      st->end_hits = glass_shift_hits - h0;
    }
    unsigned char *px = pixels_of_fb(fb);
    // (GLES_NAV_DUMP=dir: each frame's pixels written there, bottom row first, RGBA)
    if (getenv("GLES_NAV_DUMP")) {
      char fn[512];
      snprintf(fn, sizeof fn, "%s/%s_f%02d_%dx%d.rgba", getenv("GLES_NAV_DUMP"), label, fi, pw, ph);
      FILE *fo = fopen(fn, "wb");
      if (fo) {
        fwrite(px, 1, (size_t)pw * ph * 4, fo);
        fclose(fo);
      }
    }
    if (keep) {
      keep[fi] = px;
      continue;
    }
    const unsigned char *was = cmp[fi];
    if (end) st->end_diff = memcmp(was, px, (size_t)pw * ph * 4) != 0;
    double band = 30.0 * scale;
    for (int y = 0; y < ph; y++) {
      for (int x = 0; x < pw; x++) {
        size_t q = ((size_t)y * pw + x) * 4;
        int near_edge = x < band || x >= pw - band || (slide && fabs(x - cx * scale) < band);
        for (int c = 0; c < 4; c++) {
          int dd = abs((int)was[q + c] - (int)px[q + c]);
          if (!dd) continue;
          st->all_bytes++;
          if (near_edge) {
            st->edge_bytes++;
            if (dd > st->edge_max) st->edge_max = dd;
          } else {
            st->mid_bytes++;
            st->mid_sum += dd;
            if (dd > st->mid_max) st->mid_max = dd;
          }
        }
      }
    }
    free(px);
  }
  glass_shift_off = 0;
  glass_shift_mode = MB_GLASS_SHIFT_DEFAULT;
  gl_set_fixed_dt(0.0);
  (void)bytes;
}

static void nav_stats_print(const char *label, const nav_stats *st, size_t bytes) {
  double f = (double)NAV_SLIDE;
  printf("gles_render_test: nav_exit_profile %s rest blurs: root=%d chat=%d; slide frames=%d per-frame: blurs_made=%.2f "
         "shifted_hits=%.2f target_fb_resolves=%.2f ms=%.2f\n",
         label, st->rest_blurs[0], st->rest_blurs[1], NAV_SLIDE, st->blurs / f, st->hits / f, st->resolves / f,
         st->ms / f);
}

static void nav_diff_print(const char *label, const nav_stats *st, size_t bytes) {
  printf("gles_render_test: nav_exit_profile %s vs blurred anew: diff_bytes=%ld (%.4f%% of %d frames) "
         "away_from_edges: diff_bytes=%ld max_diff=%d mean=%.2f; edge_bands: diff_bytes=%ld max_diff=%d\n",
         label, st->all_bytes, 100.0 * st->all_bytes / (double)(bytes * NAV_SLIDE), NAV_SLIDE, st->mid_bytes,
         st->mid_max, st->mid_bytes ? st->mid_sum / st->mid_bytes : 0.0, st->edge_bytes, st->edge_max);
}


// A progressive blur across the top (kind 5, a scroll edge's), x0..x1 by h points, its capture id `tid`.
static void prog_top_at(float *d, double x0, double x1, double h, double tid, double cw, double ch) {
  rect_at(d, x0, 0, x1 - x0, h, 5, 0.95, 0.95, 0.96, tid, cw, ch);
  d[6] = 1.08; d[7] = 8.0; d[11] = 0.2; d[15] = 1.0; d[22] = -1.0; d[54] = (float)h; d[55] = (float)(h / 2.0);
  d[16] = (float)x0;
  d[18] = (float)x1;
}

// Whether the frame `sc` (n instances) drawn now, kept captures shown, is the same to the byte as drawn cold, every
// capture blurred anew (`blurs`: how many it made with them kept).
static int same_as_cold(const float *sc, int n, int *blurs) {
  int b0 = blurs_made;
  gl_present(sc, n, 1.0, 1.0, 1.0);
  if (blurs) *blurs = blurs_made - b0;
  unsigned char *warm = pixels_of_fb(target_fb);
  glass_forget();
  canvas_lost();
  gl_present(sc, n, 1.0, 1.0, 1.0);
  unsigned char *cold = pixels_of_fb(target_fb);
  int same = memcmp(warm, cold, (size_t)fb_w * (size_t)fb_h * 4u) == 0;
  free(warm);
  free(cold);
  return same;
}


// main_floor's page and what covers it (150 x 300 pt): the window's ground, rows of content, a progressive blur across
// the top (frosted, capture -61), two adaptive liquid capsules (-62, -63) with an icon inked by what is behind the
// first and bare adaptive words after the second, a closed blur layer and a lens with two children; where `cover`
// (alpha `cover_a`), an opaque rect over all of it (*fl: its index, the floor) and on it an adaptive liquid capsule of
// its own (-69, dark where `l_dark`) within MB_AD_MATCH_DIST of -62's but outside its box, and that capsule's icon.
// `tint`: the page's ground and rows darkened by it (what is behind the capsules changed); `e_dx`: -62 moved right.
// Returns the count.
static int mf_cover_body(float *a, int cover, double cover_a, double tint, double e_dx, int l_dark, int *fl);
// (the bare words of it sample the words' atlas from its corner, 2 * mf_w_hw x 12 texels: clear, as a context made
// anew has it and as main_floor (h) leaves it. Other segments put a glyph there (atlas_pages, bare_text_veil,
// lens_cull, ...): a segment drawing the page after main_floor clears it first, so it passes after any of them)
static void mf_atlas_corner_clear(void) {
  static const uint8_t zero[32 * 16];
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  glBindTexture(GL_TEXTURE_2D_ARRAY, atlas);
  gl_atlas_sub(0, 0, 0, 32, 16, zero);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
}
// (mf_cover_scene's capsule -62 merged (slot 23: a group of one), the cover's capsule's x, and the bare words' x and
// half width (their box's middle at x + hw): as main_floor (m) moves them past the window's left edge)
static int mf_e_merged;
static double mf_l_x = 40.0, mf_w_x = 60.0, mf_w_hw = 15.0;
static int mf_cover_scene(float *a, int cover, double cover_a, double tint, double e_dx, int l_dark, int *fl) {
  int n = mf_cover_body(a, cover, cover_a, tint, e_dx, l_dark, fl);
  // (each liquid capsule shown: slot 15 whole, what its shader's material and rim are multiplied by; liquid_at
  // leaves it 0)
  for (int i = 0; i < n; i++)
    if ((int)(a[i * MB_INST + 5] + 0.5f) == 6) a[i * MB_INST + 15] = 1.0f;
  return n;
}
static int mf_cover_body(float *a, int cover, double cover_a, double tint, double e_dx, int l_dark, int *fl) {
  const double W = 150.0, H = 300.0;
  int n = 0;
  rect_at(a + n++ * MB_INST, 0, 0, W, H, 0, 0.93 * tint, 0.94 * tint, 0.96 * tint, 0, W, H);
  for (int i = 0; i < 6; i++)
    rect_at(a + n++ * MB_INST, 0, 6 + 40 * i, W, 30, 0, (0.2 + 0.1 * i) * tint, 0.5 * tint, (0.8 - 0.1 * i) * tint,
            0, W, H);
  prog_top_at(a + n++ * MB_INST, 0, W, 40, -61, W, H);
  liquid_at(a + n * MB_INST, 8 + e_dx, 8, 40, 28, 14, -62, W, H, 0);
  if (mf_e_merged) a[n * MB_INST + 23] = 1.0f;
  n++;
  float *ic = a + n++ * MB_INST;
  rect_at(ic, 20, 14, 16, 16, 0, 0.1, 0.1, 0.1, 0, W, H);
  ic[4] = 3.0f; ic[21] = 28.0f; ic[22] = 22.0f; ic[23] = -12.0f;
  liquid_at(a + n++ * MB_INST, 100, 8, 42, 28, 14, -63, W, H, 0);
  float *w = a + n++ * MB_INST;
  rect_at(w, mf_w_x, 16, 2.0 * mf_w_hw, 12, 7, 0.10, 0.10, 0.12, 0, W, H);
  w[6] = 7.0f; w[14] = (float)(2.0 * mf_w_hw); w[15] = 12.0f; w[21] = (float)(mf_w_x + mf_w_hw); w[22] = 22.0f;
  w[23] = -(8.0f * 4096.0f + 8.0f);
  rect_at(a + n * MB_INST, 20, 120, 80, 40, 14, 0, 0, 0, 0, W, H);
  a[n++ * MB_INST + 7] = 4.0f;
  rect_at(a + n++ * MB_INST, 30, 128, 50, 24, 0, 0.9, 0.3, 0.1, 0, W, H);
  rect_at(a + n++ * MB_INST, 20, 120, 80, 40, 15, 0, 0, 0, 0, W, H);
  float *ln = a + n++ * MB_INST;
  rect_at(ln, 30, 200, 50, 40, 8, 1, 1, 1, 0, W, H);
  ln[4] = 14.0f; ln[6] = 1.1f; ln[7] = 2.0f; ln[12] = 2.0f; ln[14] = 4.0f;
  rect_at(a + n++ * MB_INST, 34, 206, 36, 14, 0, 0.9, 0.35, 0.15, 0, W, H);
  rect_at(a + n++ * MB_INST, 48, 224, 30, 10, 0, 0.1, 0.6, 0.3, 0, W, H);
  *fl = -1;
  if (!cover) return n;
  *fl = n;
  rect_at(a + n * MB_INST, 0, 0, W, H, 0, 0.0, 0.0, 0.0, 0, W, H);
  a[n++ * MB_INST + 11] = (float)cover_a;
  liquid_at(a + n++ * MB_INST, mf_l_x, 50, 40, 28, 14, -69, W, H, l_dark);
  rect_at(a + n++ * MB_INST, mf_l_x + 12, 56, 16, 16, 0, 1.0, 1.0, 1.0, 0, W, H);
  rect_at(a + n++ * MB_INST, 10, 250, 120, 12, 0, 0.8, 0.8, 0.8, 0, W, H);
  return n;
}

// main_floor: a frame (n instances of `a`, the ground r, g, b) drawn cold with the surface's pass's floor used or not
// (main_floor_off = off); where `b2` (n2 instances), drawn again after it within `dirty` (nd rects, points: x, y, w,
// h), in part. Its pixels (target_fb's, the caller's to free); in `st` what the last frame drawn did: passes begun at a
// floor, instances left undrawn under one, floors folded into the clear, instanced draws, the surface's pass's pixels
// (Mpx, gs_cover's; -1 where the context does not time).
// (what a frame of main_floor did, with floor and without: told)
#define MF_SAID(what)                                                                                             \
  printf("gles_render: main_floor %s: passes %ld folds %ld skipped %ld draws %d -> %d, %.4f -> %.4f Mpx\n", what, \
         on.passes, on.folds, on.skipped, off.draws, on.draws, off.mpx, on.mpx)
typedef struct {
  long passes, skipped, folds;
  int draws;
  double mpx;
  // (the frame missing a picture, and so drawn whole again: encode_missing, pictures_missing)
  int missing, pics_missing;
} mf_stats;
// (1: the last frame mf_frame draws finds no room for its instances, sim_inst_storage_fail, from a renderer trimmed)
static int mf_fail_upload;
// (mf_frame's context's programs: 0 as they are; 1 none made (gl_setup), each made as a frame first needs it; 2 none
// made and the UI program, plain rects' and flat bands' known to fail (prog_failed); 3 none made, plain rects'
// failing to link as it is first made (RECT_LINK))
static int mf_progs;
static unsigned char *mf_frame(const float *a, int n, const float *b2, int n2, const double (*dirty)[4], int nd,
                               double r, double g, double b, int off, mf_stats *st) {
  int was_off = main_floor_off;
  main_floor_off = off;
  if (mf_progs) {
    gl_set_prog_cache_dir(NULL);
    gl_setup();
    if (mf_progs == 2) prog_failed[MB_PROG_UI] = prog_failed[MB_SLOT_RECT] = prog_failed[MB_SLOT_FLAT] = 1;
    fault = mf_progs == 3 ? RECT_LINK : NO_FAULT;
    persistent = mf_progs == 3;
    injected = 0;
  }
  glass_forget();
  canvas_lost();
  gl_adaptive_reset();
  dirty_told = dirty_whole = dirty_n = 0;
  if (b2) {
    // (drawn whole, then told a part: the canvas made and drawn whole, the parts drawn over it)
    gl_present(a, n, r, g, b);
    gl_dirty_add(0.0, cur_h - 2.0, 2.0, 2.0);
    gl_present(a, n, r, g, b);
  }
  gl_gpu_stages_enable(1, test_gs_proc);
  glFinish();
  gs_poll();
  long p0 = main_floor_passes, s0 = main_floor_skipped, f0 = main_floor_folds;
  int d0 = instanced_draws;
  gs.cover_u = -1.0;
  gs.cover_g = 0.0;
  if (mf_fail_upload) {
    mb_render_trim();
    sim_inst_storage_fail = 1;
  }
  if (b2) {
    for (int i = 0; i < nd; i++) gl_dirty_add(dirty[i][0], dirty[i][1], dirty[i][2], dirty[i][3]);
    gl_present(b2, n2, r, g, b);
  } else {
    gl_present(a, n, r, g, b);
  }
  st->passes = main_floor_passes - p0;
  st->skipped = main_floor_skipped - s0;
  st->folds = main_floor_folds - f0;
  st->draws = instanced_draws - d0;
  st->mpx = gs.ok > 0 && gs.cover_u >= 0.0 ? gs.cover_u + gs.cover_g : -1.0;
  st->missing = encode_missing;
  st->pics_missing = pictures_missing;
  fault = NO_FAULT;
  persistent = 0;
  if (mf_fail_upload) {
    sim_inst_storage_fail = 0;
    (void)mb_render_take_gpu_error();
    mb_render_trim();
  }
  glFinish();
  gs_poll();
  double drop[22];
  gl_gpu_stages_take(drop);
  gl_gpu_stages_enable(0, NULL);
  main_floor_off = was_off;
  return pixels_of_fb(target_fb);
}

// Whether `a` (n instances; then `b2` within `dirty`, as mf_frame) comes to the same pixels drawn with the floor used
// as without it, what the frame with it did in `on` (and without it in `offst`, where given).
static int mf_same(const float *a, int n, const float *b2, int n2, const double (*dirty)[4], int nd, double r,
                   double g, double b, mf_stats *on, mf_stats *offst) {
  mf_stats o;
  unsigned char *p_off = mf_frame(a, n, b2, n2, dirty, nd, r, g, b, 1, offst ? offst : &o);
  unsigned char *p_on = mf_frame(a, n, b2, n2, dirty, nd, r, g, b, 0, on);
  int md = max_pixel_diff(p_off, p_on, (size_t)fb_w * (size_t)fb_h * 4u);
  if (md != 0) fprintf(stderr, "gles_render_test: main_floor: frames differ by %d\n", md);
  mf_stats *was = offst ? offst : &o;
  int same_missing = was->missing == on->missing && was->pics_missing == on->pics_missing;
  if (!same_missing)
    fprintf(stderr, "gles_render_test: main_floor: missing %d/%d without, %d/%d with\n", was->missing,
            was->pics_missing, on->missing, on->pics_missing);
  free(p_off);
  free(p_on);
  return md == 0 && same_missing;
}

// A page at (ox, oy) for shift_adversarial: its ground (cut to the window), a rect under a progressive blur across its
// top (the window's width less 10 pt), each variant changing that rect in one way that is not moved with the page.
enum { SHV_NONE, SHV_FADE, SHV_INK, SHV_ORC_OUT, SHV_K17, SHV_TURN_LOCAL, SHV_SMOOTH_CLIP, SHV_N };
static int shift_variant_scene(float *a, double ox, double oy, int v, double W, double H) {
  int n = 0;
  rect_at(a + n * MB_INST, ox, oy, W, H, 0, 0.97, 0.97, 0.98, 0, W, H);
  a[n * MB_INST + 16] = (float)ox;
  a[n * MB_INST + 17] = (float)oy;
  n++;
  float *c = a + n++ * MB_INST;
  rect_at(c, ox + 20, oy + 10, 50, 12, 0, 0.1, 0.2, 0.6, 0, W, H);
  c[16] = (float)ox;
  c[17] = (float)oy;
  switch (v) {
    case SHV_FADE:  // (fading from 8 pt down from the window's top, where the page is not)
      c[52] = 8.0f;
      c[53] = 6.0f;
      break;
    case SHV_INK:  // (a bare adaptive tint sampling at a place in the window that stays)
      c[21] = 45.0f;
      c[22] = 16.0f;
      c[23] = -(25.0f * 4096.0f + 6.0f);
      break;
    case SHV_ORC_OUT:  // (a rounded hole cut out of it, staying in the window)
      c[40] = 30.0f; c[41] = 12.0f; c[42] = 50.0f; c[43] = 20.0f;
      c[44] = c[45] = c[46] = c[47] = -3.0f;
      break;
    case SHV_K17:
      c[5] = 17.0f;
      break;
    case SHV_TURN_LOCAL:  // (turned about its middle, its clip in its own space: its right edge stays in the window)
      c[32] = 0.05f;
      c[33] = (float)(ox + 45);
      c[34] = (float)(oy + 16);
      c[35] = 0.0f;
      c[18] = (float)(W + 2.0);
      break;
    case SHV_SMOOTH_CLIP:  // (a smooth-cornered clip whose right edge stays 9 pt past the window's: its corner reaches in)
      c[18] = (float)(W + 9.0);
      c[24] = c[25] = c[26] = c[27] = 6.0f;
      round_clip_of(c);
      break;
    default:
      break;
  }
  prog_top_at(a + n * MB_INST, ox, W, 40, -1, W, H);
  a[n * MB_INST + 1] = (float)oy;
  a[n * MB_INST + 2] = (float)(W - 10.0);
  a[n * MB_INST + 17] = (float)oy;
  a[n * MB_INST + 54] = (float)(oy + 40.0);
  n++;
  return n;
}

// A frame the app's thread made, said to differ by `said` (x, y, w, h: w below 0 all of it; none: nothing said), laid
// out at w x h points on ground (r, g, b) (Android's mb_host_present into frame_mail.h).
static void fm_made_frame(const double *said, int n_said, double w, double h, double r, double g, double b) {
  for (int i = 0; i < n_said; i++) fm_said(said[i * 4], said[i * 4 + 1], said[i * 4 + 2], said[i * 4 + 3]);
  float *f = fm_present(MB_INST, 1, r, g, b, w, h, 3.0);
  memset(f, 0, MB_INST * sizeof(float));
}

// (what eases, as fm_quiet asks it: how often asked, and what the surface was said to show as it was)
static int fm_settle_asked, fm_settle_saw_shown;
static int fm_still(void) {
  fm_settle_asked++;
  fm_settle_saw_shown = __atomic_load_n(&fm_shown_ok, __ATOMIC_ACQUIRE);
  return 0;
}
static int fm_easing(void) {
  fm_settle_asked++;
  return 1;
}

typedef struct {
  unsigned gen;
  _Atomic int done;
  int rc;
  uint64_t elapsed_ns;
  uint64_t start_ns, wake_ns;  // CLOCK_MONOTONIC as the wait began and as it returned
  pthread_mutex_t mu;          // (with cv) start_ns is stamped before the checker's own clock starts
  pthread_cond_t cv;
  int started;
} ahead_wait_probe;

static void *ahead_wait_probe_run(void *arg) {
  ahead_wait_probe *p = (ahead_wait_probe *)arg;
  pthread_mutex_lock(&p->mu);
  p->start_ns = ahead_monotonic_ns();
  p->started = 1;
  pthread_cond_signal(&p->cv);
  pthread_mutex_unlock(&p->mu);
  p->rc = gl_progs_ahead_wait_quiet(p->gen, MB_PROG_UI);
  p->wake_ns = ahead_monotonic_ns();
  p->elapsed_ns = p->wake_ns - p->start_ns;
  __atomic_store_n(&p->done, 1, __ATOMIC_RELEASE);
  return NULL;
}

// Starts the waiter and returns once it has stamped start_ns: the checker's sleeps are counted from a wait already
// begun, however late the thread was scheduled.
static int ahead_probe_spawn(pthread_t *th, ahead_wait_probe *p) {
  pthread_mutex_init(&p->mu, NULL);
  pthread_cond_init(&p->cv, NULL);
  p->started = 0;
  if (pthread_create(th, NULL, ahead_wait_probe_run, p) != 0) {
    pthread_cond_destroy(&p->cv);
    pthread_mutex_destroy(&p->mu);
    return -1;
  }
  pthread_mutex_lock(&p->mu);
  while (!p->started) pthread_cond_wait(&p->cv, &p->mu);
  pthread_mutex_unlock(&p->mu);
  return 0;
}

static int ahead_probe_join(pthread_t th, ahead_wait_probe *p) {
  int rc = pthread_join(th, NULL);
  pthread_cond_destroy(&p->cv);
  pthread_mutex_destroy(&p->mu);
  return rc;
}

// (still waiting, or woke legitimately: `release_ns` is the earliest the gate may let it go) The checker's own
// sleep can run long on a shared machine: a waiter seen done only after its release time is no early wake. `done`
// is read before the clock, so a waiter seen done woke before `now`.
static int ahead_probe_not_early(ahead_wait_probe *p, uint64_t release_ns) {
  if (!__atomic_load_n(&p->done, __ATOMIC_ACQUIRE)) return 1;
  return ahead_monotonic_ns() >= release_ns;
}

static void ahead_sleep_ms(int ms) {
  struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
  nanosleep(&ts, NULL);
}

typedef struct {
  GLuint program;
  int reset, started;
} ahead_link_probe;

static void *ahead_link_probe_run(void *arg) {
  ahead_link_probe *probe = arg;
  pthread_mutex_lock(&ahead_mu);
  unsigned gen = ahead_gen;
  ahead_compiling |= 1u << MB_PROG_LIQUID_SINGLE;
  probe->started = 1;
  pthread_cond_broadcast(&ahead_cv);
  pthread_mutex_unlock(&ahead_mu);
  ahead_sleep_ms(20);
  if (probe->reset) ahead_reset();
  else ahead_finish(gen, MB_PROG_LIQUID_SINGLE, probe->program);
  return NULL;
}

// Regression test for gl_progs_ahead_order and the CLOCK_MONOTONIC foreground-frame / active-animation gate.
static void progs_ahead_gate_test(void) {
  int f0 = failed;

  // 1) Order table: exact permutation of 0..MB_SLOTS-1, essential shaders including MB_PROG_FROSTED ahead of optional slots.
  unsigned seen = 0;
  int pos[MB_SLOTS];
  for (int i = 0; i < MB_SLOTS; i++) pos[i] = -1;
  for (int i = 0; i < MB_SLOTS; i++) {
    int slot = gl_progs_ahead_order[i];
    CHECK(slot >= 0 && slot < MB_SLOTS);
    if (slot >= 0 && slot < MB_SLOTS) {
      CHECK((seen & (1u << slot)) == 0);
      seen |= 1u << slot;
      pos[slot] = i;
    }
  }
  CHECK(MB_SLOTS == 13 && seen == slots_all());
  {
    static const int want[MB_SLOTS] = {
        MB_PROG_UI,       MB_SLOT_RECT,         MB_SLOT_FLAT,          MB_SLOT_POST,     MB_PROG_FROSTED,
        MB_PROG_UI_AD,    MB_PROG_LIQUID_PLAIN, MB_PROG_LIQUID_SINGLE, MB_SLOT_VEIL,     MB_SLOT_ADAPTIVE,
        MB_SLOT_AD_PEAK,  MB_PROG_LENS,         MB_PROG_LIQUID_MERGED,
    };
    for (int i = 0; i < MB_SLOTS; i++) CHECK(gl_progs_ahead_order[i] == want[i]);
  }
  CHECK(pos[MB_PROG_UI] == 0);
  CHECK(pos[MB_SLOT_POST] == 3);
  CHECK(pos[MB_PROG_FROSTED] == 4);
  CHECK(pos[MB_PROG_UI] < pos[MB_SLOT_POST]);
  CHECK(pos[MB_SLOT_POST] < pos[MB_PROG_FROSTED]);
  CHECK(pos[MB_PROG_FROSTED] < pos[MB_PROG_UI_AD]);
  CHECK(pos[MB_PROG_FROSTED] < pos[MB_PROG_LIQUID_PLAIN]);
  CHECK(pos[MB_PROG_FROSTED] < pos[MB_PROG_LIQUID_SINGLE]);
  CHECK(pos[MB_PROG_LIQUID_SINGLE] < pos[MB_SLOT_VEIL]);
  CHECK(pos[MB_PROG_LIQUID_SINGLE] < pos[MB_PROG_LENS]);
  CHECK(pos[MB_PROG_LIQUID_SINGLE] < pos[MB_PROG_LIQUID_MERGED]);

  // 2) Deterministic timestamp state machine (isolated frame => 4 ms yield; <50 ms gap => 120 ms cooldown).
  ahead_reset();
  pthread_mutex_lock(&ahead_mu);
  CHECK(ahead_in_frame == 0 && ahead_last_frame_end_ns == 0 && ahead_busy_until_ns == 0);
  pthread_mutex_unlock(&ahead_mu);

  gl_progs_ahead_frame_begin();
  pthread_mutex_lock(&ahead_mu);
  CHECK(ahead_in_frame == 1);
  pthread_mutex_unlock(&ahead_mu);

  uint64_t t0 = 1000000000ull;
  gl_progs_ahead_frame_end_at(t0, 0);
  pthread_mutex_lock(&ahead_mu);
  CHECK(ahead_in_frame == 0);
  CHECK(ahead_last_frame_end_ns == t0);
  CHECK(ahead_busy_until_ns == t0 + MB_AHEAD_IDLE_YIELD_NS);
  pthread_mutex_unlock(&ahead_mu);

  // Adjacent frame 8.33 ms later (120 Hz < 50 ms) => 120 ms active-animation cooldown.
  uint64_t t1 = t0 + 8333333ull;
  gl_progs_ahead_frame_begin();
  gl_progs_ahead_frame_end_at(t1, 0);
  pthread_mutex_lock(&ahead_mu);
  CHECK(ahead_in_frame == 0);
  CHECK(ahead_last_frame_end_ns == t1);
  CHECK(ahead_busy_until_ns == t1 + MB_AHEAD_ANIM_COOLDOWN_NS);
  pthread_mutex_unlock(&ahead_mu);

  // Frame exactly at 50 ms boundary (not < 50 ms) => isolated 4 ms yield again.
  uint64_t t2 = t1 + MB_AHEAD_ANIM_GAP_NS;
  gl_progs_ahead_frame_begin();
  gl_progs_ahead_frame_end_at(t2, 0);
  pthread_mutex_lock(&ahead_mu);
  CHECK(ahead_in_frame == 0);
  CHECK(ahead_last_frame_end_ns == t2);
  CHECK(ahead_busy_until_ns == t2 + MB_AHEAD_IDLE_YIELD_NS);
  pthread_mutex_unlock(&ahead_mu);

  unsigned essential = 0;
  for (int i = 0; i < 8; i++) essential |= 1u << gl_progs_ahead_order[i];
  CHECK(essential == MB_AHEAD_ESSENTIAL_MASK);
  CHECK(MB_AHEAD_ESSENTIAL_MASK & (1u << MB_PROG_LIQUID_SINGLE));
  CHECK(MB_AHEAD_ESSENTIAL_MASK & (1u << MB_PROG_FROSTED));
  CHECK(MB_AHEAD_ESSENTIAL_MASK & (1u << MB_SLOT_POST));
  CHECK(__builtin_popcount(MB_AHEAD_ESSENTIAL_MASK) == 8);
  CHECK(MB_AHEAD_LIGHT_YIELD_NS == 1500000ull);
  CHECK(ahead_light_frame(1999999, 64, 0, 0));
  CHECK(!ahead_light_frame(2000000, 5, 0, 0));
  CHECK(!ahead_light_frame(500000, 65, 0, 0));
  CHECK(!ahead_light_frame(500000, 5, 0, 1));
  CHECK(!ahead_light_frame(500000, 5, MB_SCAN_GLASS, 0));
  CHECK(!ahead_light_frame(500000, 5, MB_SCAN_VEIL, 0));
  CHECK(!ahead_light_frame(500000, 5, MB_SCAN_BLUR_LAYER, 0));

  // Light 120 Hz startup frames leave room for essential links until the last publication.
  ahead_reset();
  ahead_take(MB_PROG_UI);
  uint64_t end = t0;
  int wait_checks = 0;
  for (int i = 0; i <= 8; i++, end += 8333333ull) {
    if (i >= 2) ahead_progs[gl_progs_ahead_order[i - 1]] = 1;
    gl_progs_ahead_frame_begin();
    gl_progs_ahead_frame_end_at(end, ahead_light_frame(500000, 5, 0, 0));
    uint64_t expected = i < 8 ? MB_AHEAD_LIGHT_YIELD_NS : MB_AHEAD_ANIM_COOLDOWN_NS;
    if (!i) expected = MB_AHEAD_IDLE_YIELD_NS;
    CHECK(ahead_busy_until_ns == end + expected);
    CHECK(ahead_slot_deadline(MB_SLOT_POST) == end + expected);
    CHECK(ahead_slot_deadline(MB_PROG_LIQUID_SINGLE) == end + expected);
    CHECK(ahead_slot_deadline(MB_PROG_FROSTED) == end + expected);
    if (i) CHECK(ahead_slot_deadline(MB_SLOT_VEIL) == end + MB_AHEAD_ANIM_COOLDOWN_NS);
    // (each slot published at the frame after its own place in the order: i - 1 == pos[slot] - 1)
    if (i == pos[MB_SLOT_POST]) {
      CHECK(gl_progs_ahead_wait_quiet(ahead_gen, MB_SLOT_POST) == 1);
      wait_checks++;
    }
    if (i == pos[MB_PROG_FROSTED]) {
      CHECK(gl_progs_ahead_wait_quiet(ahead_gen, MB_PROG_FROSTED) == 1);
      wait_checks++;
    }
    if (i == pos[MB_PROG_LIQUID_SINGLE]) {
      CHECK(gl_progs_ahead_wait_quiet(ahead_gen, MB_PROG_LIQUID_SINGLE) == 1);
      wait_checks++;
    }
  }
  CHECK(wait_checks == 3);

  // 3a) Multithreaded: frame_begin blocks wait_quiet; isolated frame_end releases after ~4 ms.
  ahead_reset();
  pthread_mutex_lock(&ahead_mu);
  unsigned gen = ahead_gen;
  pthread_mutex_unlock(&ahead_mu);
  gl_progs_ahead_frame_begin();
  // The wake is timed from frame_end, not from the wait's start: the 25 ms hold may oversleep on a shared machine,
  // and only the release after frame_end tells the 4 ms idle yield from the 120 ms active-animation cooldown.
  ahead_wait_probe probe = {.gen = gen, .done = 0, .rc = -1};
  pthread_t th;
  CHECK(ahead_probe_spawn(&th, &probe) == 0);
  ahead_sleep_ms(25);
  CHECK(__atomic_load_n(&probe.done, __ATOMIC_ACQUIRE) == 0);
  uint64_t end_ns = ahead_monotonic_ns();
  gl_progs_ahead_frame_end_at(ahead_monotonic_ns(), 0);
  CHECK(ahead_probe_join(th, &probe) == 0);
  CHECK(probe.rc == 1);
  CHECK(probe.elapsed_ns >= 25000000ull);
  CHECK(probe.wake_ns >= end_ns + MB_AHEAD_IDLE_YIELD_NS);
  CHECK(probe.wake_ns - end_ns < 100000000ull);

  // 3b) Multithreaded: two frames <50 ms apart trigger 120 ms active-animation cooldown.
  ahead_reset();
  pthread_mutex_lock(&ahead_mu);
  gen = ahead_gen;
  pthread_mutex_unlock(&ahead_mu);
  // The two frames end 8.33 ms apart by their own stamps (a slept 8 ms gap can run past 50 ms on a shared machine),
  // and the release is timed from the second frame's end, not from when the waiter thread got to start.
  uint64_t e1 = ahead_monotonic_ns(), e2 = e1 + 8333333ull;
  gl_progs_ahead_frame_begin();
  gl_progs_ahead_frame_end_at(e1, 0);
  gl_progs_ahead_frame_begin();
  gl_progs_ahead_frame_end_at(e2, 0);
  probe = (ahead_wait_probe){.gen = gen, .done = 0, .rc = -1};
  CHECK(ahead_probe_spawn(&th, &probe) == 0);
  ahead_sleep_ms(40);
  CHECK(ahead_probe_not_early(&probe, e2 + MB_AHEAD_ANIM_COOLDOWN_NS));
  CHECK(ahead_probe_join(th, &probe) == 0);
  CHECK(probe.rc == 1);
  CHECK(probe.wake_ns >= e2 + MB_AHEAD_ANIM_COOLDOWN_NS);

  // 3c) Multithreaded: gl_progs_ahead_fence() wakes active-cooldown waiter in <20 ms with rc == 0.
  ahead_reset();
  pthread_mutex_lock(&ahead_mu);
  gen = ahead_gen;
  pthread_mutex_unlock(&ahead_mu);
  e1 = ahead_monotonic_ns();
  e2 = e1 + 8333333ull;
  gl_progs_ahead_frame_begin();
  gl_progs_ahead_frame_end_at(e1, 0);
  gl_progs_ahead_frame_begin();
  gl_progs_ahead_frame_end_at(e2, 0);
  probe = (ahead_wait_probe){.gen = gen, .done = 0, .rc = -1};
  CHECK(ahead_probe_spawn(&th, &probe) == 0);
  ahead_sleep_ms(5);
  CHECK(__atomic_load_n(&probe.done, __ATOMIC_ACQUIRE) == 0);
  uint64_t fence_t0 = ahead_monotonic_ns();
  gl_progs_ahead_fence();
  CHECK(ahead_probe_join(th, &probe) == 0);
  CHECK(probe.rc == 0);
  CHECK(probe.wake_ns < fence_t0 + 20000000ull);

  // 3d) Multithreaded: gl_progs_ahead_fence() wakes in-frame waiter in <20 ms with rc == 0, without clearing
  // ahead_in_frame; ahead_reset() clears ahead_in_frame.
  ahead_reset();
  pthread_mutex_lock(&ahead_mu);
  gen = ahead_gen;
  pthread_mutex_unlock(&ahead_mu);
  gl_progs_ahead_frame_begin();
  probe = (ahead_wait_probe){.gen = gen, .done = 0, .rc = -1};
  CHECK(ahead_probe_spawn(&th, &probe) == 0);
  ahead_sleep_ms(5);
  CHECK(__atomic_load_n(&probe.done, __ATOMIC_ACQUIRE) == 0);
  fence_t0 = ahead_monotonic_ns();
  gl_progs_ahead_fence();
  CHECK(ahead_probe_join(th, &probe) == 0);
  CHECK(probe.rc == 0);
  CHECK(probe.wake_ns < fence_t0 + 20000000ull);
  pthread_mutex_lock(&ahead_mu);
  CHECK(ahead_in_frame == 1);
  pthread_mutex_unlock(&ahead_mu);
  ahead_reset();
  pthread_mutex_lock(&ahead_mu);
  CHECK(ahead_in_frame == 0);
  pthread_mutex_unlock(&ahead_mu);

  // 4) First use joins a link, waking on success, failure or context reset.
  const int slot = MB_PROG_LIQUID_SINGLE;
  const unsigned bit = 1u << slot;
  for (int i = 0; i < 3; i++) {
    ahead_reset();
    ahead_link_probe link = {.program = i == 0 ? 1234u : 0, .reset = i == 2};
    int rc = pthread_create(&th, NULL, ahead_link_probe_run, &link);
    CHECK(rc == 0);
    if (rc) return;
    pthread_mutex_lock(&ahead_mu);
    while (!link.started) pthread_cond_wait(&ahead_cv, &ahead_mu);
    pthread_mutex_unlock(&ahead_mu);
    uint64_t start = ahead_monotonic_ns();
    GLuint p = ahead_take_wait(slot);
    uint64_t elapsed = ahead_monotonic_ns() - start;
    CHECK(pthread_join(th, NULL) == 0);
    CHECK(p == link.program);
    CHECK(elapsed < 200000000ull);
    pthread_mutex_lock(&ahead_mu);
    CHECK(!(ahead_compiling & bit) && (ahead_claimed & bit) && !ahead_progs[slot]);
    pthread_mutex_unlock(&ahead_mu);
  }

  // 5) A late completion cannot release a new link. A cache hit claims it without waiting.
  ahead_reset();
  pthread_mutex_lock(&ahead_mu);
  gen = ahead_gen;
  ahead_compiling |= bit;
  pthread_mutex_unlock(&ahead_mu);
  gl_progs_ahead_fence();
  pthread_mutex_lock(&ahead_mu);
  CHECK(!(ahead_compiling & bit));
  ahead_compiling |= bit;
  pthread_mutex_unlock(&ahead_mu);
  CHECK(!ahead_finish(gen, slot, 1234));
  uint64_t start = ahead_monotonic_ns();
  CHECK(ahead_take(slot) == 0);
  CHECK(ahead_monotonic_ns() - start < 20000000ull);
  pthread_mutex_lock(&ahead_mu);
  CHECK((ahead_compiling & bit) && (ahead_claimed & bit));
  pthread_mutex_unlock(&ahead_mu);
  CHECK(!ahead_finish(ahead_gen, slot, 1234));
  ahead_reset();

  if (failed == f0) printf("gles_render: progs_ahead_gate ok\n");
}

// frame_mail.h's frames that show nothing new (fm_quiet): let go only where told no part, as the one handed over
// before, nothing waiting or let go undrawn, nothing easing, and the surface showing the frame kept whole (fm_shown,
// set by the drawing thread once it is drawn so: android_host.c).
static void frame_mail_quiet_test(void) {
  int f0 = failed;
  static const double nothing[4] = {0, 0, 0, 0}, part[4] = {10, 10, 20, 20}, all[4] = {0, 0, -1, -1};
  handed_frame got;
  fm_shown(0);
  // the first frame: whole; drawn, the surface showing it
  fm_made_frame(all, 1, 351, 805, 1, 1, 1);
  CHECK(!fm_quiet(fm_still));
  CHECK(fm_publish());
  CHECK(fm_take(&got));
  fm_keep(&got, 1);
  CHECK(dirty_told && dirty_whole);
  // (taken, not drawn yet: a frame showing nothing new of it is handed over, its drawing not known whole)
  fm_made_frame(nothing, 1, 351, 805, 1, 1, 1);
  CHECK(!fm_quiet(fm_still));
  fm_shown(1);
  CHECK(fm_quiet(fm_still));
  // (adaptive glass easing: its frames drawn)
  CHECK(!fm_quiet(fm_easing));
  fm_drop_made();
  CHECK(!fm_made.has && !fm_publish());
  // what it said: a part, all of it, nothing said at all
  fm_made_frame(part, 1, 351, 805, 1, 1, 1);
  CHECK(!fm_quiet(fm_still));
  fm_drop_made();
  fm_made_frame(all, 1, 351, 805, 1, 1, 1);
  CHECK(!fm_quiet(fm_still));
  fm_drop_made();
  fm_made_frame(NULL, 0, 351, 805, 1, 1, 1);
  CHECK(!fm_quiet(fm_still));
  fm_drop_made();
  // (presented twice in one frame: the second joined to the first's part)
  fm_made_frame(part, 1, 351, 805, 1, 1, 1);
  fm_made_frame(nothing, 1, 351, 805, 1, 1, 1);
  CHECK(!fm_quiet(fm_still));
  fm_drop_made();
  // laid out at another size or scale, on another ground
  fm_made_frame(nothing, 1, 351, 600, 1, 1, 1);
  CHECK(!fm_quiet(fm_still));
  fm_drop_made();
  fm_made_frame(nothing, 1, 351, 805, 0, 0, 0);
  CHECK(!fm_quiet(fm_still));
  fm_drop_made();
  fm_said(0, 0, 0, 0);
  float *f = fm_present(MB_INST, 1, 1, 1, 1, 351, 805, 2.0);
  memset(f, 0, MB_INST * sizeof(float));
  CHECK(!fm_quiet(fm_still));
  fm_drop_made();
  // a frame waiting: one showing nothing new of it handed over in its place (both drawn as one)
  fm_made_frame(part, 1, 351, 805, 1, 1, 1);
  CHECK(fm_publish());
  fm_made_frame(nothing, 1, 351, 805, 1, 1, 1);
  CHECK(!fm_quiet(fm_still));
  CHECK(fm_publish());
  CHECK(fm_pending.said.told && fm_pending.said.n == 1);
  CHECK(fm_take(&got));
  fm_keep(&got, 1);
  fm_shown(1);
  // a frame let go undrawn (a GL context gone): the next drawn whole
  fm_made_frame(part, 1, 351, 805, 1, 1, 1);
  CHECK(fm_publish());
  fm_drop_pending();
  fm_made_frame(nothing, 1, 351, 805, 1, 1, 1);
  CHECK(!fm_quiet(fm_still));
  CHECK(fm_publish());
  CHECK(fm_pending.said.whole);
  CHECK(fm_take(&got));
  fm_keep(&got, 1);
  fm_shown(1);
  fm_made_frame(nothing, 1, 351, 805, 1, 1, 1);
  CHECK(fm_quiet(fm_still));
  fm_drop_made();
  // a frame taken only for a read back (glSync): not shown, nothing after it let go till one is drawn whole
  fm_made_frame(part, 1, 351, 805, 1, 1, 1);
  CHECK(fm_publish());
  CHECK(fm_take(&got));
  fm_keep(&got, 0);
  fm_made_frame(nothing, 1, 351, 805, 1, 1, 1);
  CHECK(!fm_quiet(fm_still));
  fm_drop_made();
  // a picture missing in the frame drawn (fm_shown(0) by the host): the next drawn
  fm_shown(0);
  fm_made_frame(nothing, 1, 351, 805, 1, 1, 1);
  CHECK(!fm_quiet(fm_still));
  CHECK(fm_publish());
  CHECK(fm_take(&got));
  fm_keep(&got, 1);
  CHECK(!dirty_whole && dirty_told && dirty_n == 0);
  fm_shown(1);
  fm_made_frame(nothing, 1, 351, 805, 1, 1, 1);
  CHECK(fm_quiet(fm_still));
  fm_drop_made();
  // (what eases asked only once the surface is said to show the frame kept: the drawing thread says what eases, then
  // that it is shown, so read the other way round what eases is never older than what is shown)
  fm_made_frame(nothing, 1, 351, 805, 1, 1, 1);
  fm_shown(0);
  fm_settle_asked = 0;
  CHECK(!fm_quiet(fm_still));
  CHECK(fm_settle_asked == 0);
  fm_shown(1);
  CHECK(fm_quiet(fm_still));
  CHECK(fm_settle_asked == 1 && fm_settle_saw_shown == 1);
  fm_drop_made();
  // Pending damage follows only the second shift, including when the sum cancels.
  {
    said_parts was = {0}, now = {0};
    said_add(&was, 10, 95, 60, 5);
    said_add(&now, 10, 90, 60, 10);
    said_parts both = now;
    said_join(&both, &was, 2);
    CHECK(!both.whole && !both.has_shift && both.n == 1 && both.r[0][1] == 90 && both.r[0][3] == 10);
    said_shift(&now, 10, 10, 60, 90, 0, -20);
    both = now;
    said_join(&both, &was, 2);
    CHECK(!both.whole && both.has_shift && both.shift_dy_px == -20 && both.n == 2 && both.r[1][1] == 85);
    said_shift(&was, 10, 10, 60, 90, 0, -10);
    both = (said_parts){0};
    said_add(&both, 20, 12, 4, 2);
    said_join(&both, &was, 2);
    CHECK(!both.whole && both.has_shift && both.shift_dy_px == -10 && both.n == 2 && both.r[1][1] == 95);
    both = now;
    said_join(&both, &was, 2);
    CHECK(!both.whole && both.has_shift && both.shift_dy_px == -30 && both.n == 2);
    CHECK(both.r[1][1] == 85 && both.r[1][3] == 5);
    both = now;
    both.shift_dy_px = 10;
    said_join(&both, &was, 2);
    CHECK(!both.whole && !both.has_shift && both.n == 1); // older strip moved out
    for (int i = 0; i < 5; i++) {
      both = now;
      if (i == 0) both.shift_cx++;
      if (i == 1) both.shift_dy_px = -169; // 179 == height * scale - 1
      if (i == 2) both.whole = 1;
      if (i == 3) both.shift_dy_px = INT32_MIN;
      if (i == 4) both.told = 0;
      said_join(&both, &was, 2);
      CHECK(both.told && both.whole && !both.has_shift);
    }
    was = (said_parts){0};
    said_add(&was, 5, 15, 20, 20);
    both = now;
    both.shift_dx_px = 4;
    said_join(&both, &was, 2);
    CHECK(both.n == 3 && both.r[1][0] == 5 && both.r[1][1] == 15 && both.r[1][2] == 5 && both.r[1][3] == 20);
    CHECK(both.r[2][0] == 12 && both.r[2][1] == 10 && both.r[2][2] == 15 && both.r[2][3] == 15);
  }
  // Exercise both handoff points with matching layouts.
  {
    const double strip[4] = {0, 795, 351, 10};
    for (int i = 0; i < 3; i++) {
      fm_said_shift(0, 0, 351, 805, 0, -30);
      fm_made_frame(strip, 1, 351, 805, 1, 1, 1);
      if (i != 1) CHECK(fm_publish());
    }
    CHECK(fm_take(&got));
    CHECK(!got.said.whole && got.said.has_shift && got.said.shift_dy_px == -90 && got.said.n == 3);
    CHECK(got.said.r[0][1] == 795 && got.said.r[1][1] == 785 && got.said.r[2][1] == 775);
    fm_keep(&got, 1);
    shift_has = dirty_told = dirty_whole = dirty_n = 0;
  }
  // ScrollShift + frame_mail overwrite / drop / glSync fallback tests
  {
    fm_shown(1);
    // 1) A frame with ScrollShift is never quiet, and fm_keep(shown=1) delivers shift fields.
    fm_said_shift(0, 0, 351, 805, 0, -40);
    fm_said(0, 765, 351, 40);
    float *sf = fm_present(MB_INST, 1, 1, 1, 1, 351, 805, 2.0);
    memset(sf, 0, MB_INST * sizeof(float));
    CHECK(!fm_quiet(fm_still));
    CHECK(fm_publish());
    CHECK(fm_take(&got));
    fm_keep(&got, 1);
    CHECK(shift_has == 1 && shift_dx_px == 0 && shift_dy_px == -40);
    CHECK(shift_cx == 0.0 && shift_cy == 0.0 && shift_cw == 351.0 && shift_ch == 805.0);
    CHECK(dirty_told && !dirty_whole && dirty_n == 1);
    shift_has = 0;

    // 2) A different scale still invalidates a pending shift.
    fm_said_shift(0, 0, 351, 805, 0, -20);
    fm_said(0, 785, 351, 20);
    sf = fm_present(MB_INST, 1, 1, 1, 1, 351, 805, 2.0);
    memset(sf, 0, MB_INST * sizeof(float));
    CHECK(fm_publish());
    fm_made_frame(part, 1, 351, 805, 1, 1, 1);
    CHECK(fm_publish());
    CHECK(fm_pending.said.whole && !fm_pending.said.has_shift);
    CHECK(fm_take(&got));
    fm_keep(&got, 1);
    CHECK(dirty_whole && !shift_has);

    // 3) A different scale still invalidates the newer shift.
    fm_made_frame(part, 1, 351, 805, 1, 1, 1);
    CHECK(fm_publish());
    fm_said_shift(0, 0, 351, 805, 0, -24);
    fm_said(0, 781, 351, 24);
    sf = fm_present(MB_INST, 1, 1, 1, 1, 351, 805, 2.0);
    memset(sf, 0, MB_INST * sizeof(float));
    CHECK(fm_publish());
    CHECK(fm_pending.said.whole && !fm_pending.said.has_shift);
    CHECK(fm_take(&got));
    fm_keep(&got, 1);
    CHECK(dirty_whole && !shift_has);

    // 4) fm_drop_pending before shift -> whole=1, has_shift=0
    fm_made_frame(part, 1, 351, 805, 1, 1, 1);
    CHECK(fm_publish());
    fm_drop_pending();
    fm_said_shift(0, 0, 351, 805, 0, -16);
    fm_said(0, 789, 351, 16);
    sf = fm_present(MB_INST, 1, 1, 1, 1, 351, 805, 2.0);
    memset(sf, 0, MB_INST * sizeof(float));
    CHECK(fm_publish());
    CHECK(fm_pending.said.whole && !fm_pending.said.has_shift);
    CHECK(fm_take(&got));
    fm_keep(&got, 1);
    CHECK(dirty_whole && !shift_has);

    // 5) glSync readback (shown=0) clears shift_has and canvas_ok
    fm_said_shift(0, 0, 351, 805, 0, -16);
    fm_said(0, 789, 351, 16);
    sf = fm_present(MB_INST, 1, 1, 1, 1, 351, 805, 2.0);
    memset(sf, 0, MB_INST * sizeof(float));
    CHECK(fm_publish());
    CHECK(fm_take(&got));
    offscreen = 0;
    canvas_ok = 1;
    fm_keep(&got, 0);
    CHECK(!shift_has && !canvas_ok);
    offscreen = 1;
  }
  dirty_told = dirty_whole = dirty_n = 0;
  shift_has = 0;
  if (failed == f0) printf("gles_render: frame_mail_quiet ok\n");
}

static void scroll_compare(const char *label, GLuint fb, const unsigned char *ref, double scale, int keyboard) {
  unsigned char *got = pixels_of_fb(fb);
  int pixels = fb_w * fb_h, changed = 0, large = 0, peak = 0;
  for (int i = 0; i < pixels; i++) {
    int delta = max_pixel_diff(got + 4 * i, ref + 4 * i, 4);
    if (delta > peak) peak = delta;
    changed += delta != 0;
    large += delta >= 2;
  }
  printf("scroll_%s %.1fx keyboard=%d max_diff=%d changed=%d/%d >=2=%d\n",
         label, scale, keyboard, peak, changed, pixels, large);
  CHECK(!large && changed * 200 < pixels);
  if (scale <= 2) CHECK(!changed);
  free(got);
}

static void scroll_bands(double left, double w, double h, double scale, int dy) {
  mb_host_render_scroll_shift(left, 0, w - left, h, 0, dy);
  mb_host_render_dirty(0, 0, w, 90);
  mb_host_render_dirty(0, h - 90, w, 90);
  mb_host_render_dirty(left, 0, 1 / scale - left, h);
  double edge = floor(w * scale) / scale;
  if (edge < w) mb_host_render_dirty(edge, 0, w - edge, h);
}

// The first pending frame changes a row's color. The later frame carries
// that edit, so moving only the exposed strips would leave the old color.
static void scroll_mail_test(GLuint fb, double scale) {
  static const int steps[][2] = {{-18, -18}, {-18, 18}, {-18, 0}, {0, -18}};
  static const char *labels[] = {"mail_add", "mail_cancel", "mail_first", "mail_last"};
  const double w = 351, h = 805;
  float row[MB_INST];
  for (int k = 0; k < 4; k++) {
    int total = steps[k][0] + steps[k][1];
    mb_render_trim();
    CHECK(!canvas_ok);
    rect_at(row, 15, 390 + total / scale, 300, 30, 0, 0, 1, 0, 0, w, h);
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(row, 1, 1, 1, 1);
    unsigned char *ref = pixels_of_fb(fb);
    rect_at(row, 15, 390, 300, 30, 0, 1, 0, 0, 0, w, h);
    mb_host_render_scroll_shift(0, 0, w, h, 0, -18);
    mb_host_render_dirty(0, h - 18 / scale, w, 18 / scale);
    gl_present(row, 1, 1, 1, 1);
    GLuint prior = canvas_fb;
    CHECK(canvas_ok && prior && !canvas_fb2);
    double y = 390;
    for (int i = 0; i < 2; i++) {
      int dy = steps[k][i];
      y += dy / scale;
      if (dy) {
        fm_said_shift(0, 0, w, h, 0, dy);
        fm_said(0, dy > 0 ? 0 : h + dy / scale, w, fabs(dy / scale));
      }
      if (!i) fm_said(15, y, 300, 30);
      else fm_said(0, 0, 0, 0);
      float *f = fm_present(gl_frame_floats(1), 1, 1, 1, 1, w, h, scale);
      rect_at(f, 15, y, 300, 30, 0, 0, 1, 0, 0, w, h);
      CHECK(fm_publish());
    }
    handed_frame got;
    CHECK(fm_take(&got));
    CHECK(!got.said.whole && got.said.has_shift == (total != 0) && got.said.shift_dy_px == total);
    fm_keep(&got, 1);
    gl_present_kept(kept_count, kept_r, kept_g, kept_b);
    CHECK(canvas_ok && (total ? canvas_fb2 == prior && canvas_fb != prior : canvas_fb == prior));
    scroll_compare(labels[k], fb, ref, scale, 0);
    free(ref);
  }
}

// Keep both turns still for one step, spin through a reversal, then
// remove and restore them. The nested rows and two glass bars stay put in
// the instance stream. Check every swap against the same frame drawn whole.
static void scroll_overlay_test(GLuint fb, float *sc, int base, double scale) {
  const double w = 351, h = 805;
  static const int offset[] = {0, -18, -36, -18, 0, -18, -36, -18};
  static const char *labels[] = {"start", "fixed", "spin", "spin_back", "remove", "add", "spin_again", "remove_again"};
  enum { frames = sizeof offset / sizeof offset[0] };
  unsigned char *refs[frames] = {0};
  for (int replay = 0; replay < 2; replay++) {
    mb_render_trim();
    for (int i = 0; i < frames; i++) {
      int visible = i != 4 && i != 7;
      int n = base + 2 * visible;
      sc[1] = (float)(offset[i] / scale);
      for (int j = 0; visible && j < 2; j++) {
        float *a = sc + (base + j) * MB_INST;
        rect_at(a, j ? 256 : 64, j ? 494 : 292, 32, 12, j ? 10 : 0, 1, 0.2, 0.1, 0, w, h);
        a[32] = i < 2 ? 0.7f : (float)(0.45 * i);
        a[33] = a[0] + 16;
        a[34] = a[1] + 6;
        if (j) {
          a[4] = 2;
          a[12] = 0.1f;
          a[13] = a[15] = 0.5f;
          a[14] = 0.9f;
        }
      }
      if (!replay) {
        if (!i) continue;
        mb_host_render_dirty(0, 0, -1, -1);
        gl_present(sc, n, 0.94, 0.95, 0.97);
        refs[i] = pixels_of_fb(fb);
        continue;
      }
      GLuint prior = canvas_fb;
      int dy = i ? offset[i] - offset[i - 1] : 18;
      scroll_bands(sc[16], w, h, scale, dy);
      // Radius ceil(hypot(16 + 2, 6 + 2)) = 20 around each pivot.
      for (int j = 0; j < 2; j++) {
        double x = j ? 252 : 60, y = j ? 480 : 278;
        mb_host_render_dirty(x, y, 40, 40);
        if (i && i != 5) mb_host_render_dirty(x, y + dy / scale, 40, 40);
      }
      gl_present(sc, n, 0.94, 0.95, 0.97);
      CHECK(canvas_ok && canvas_fb);
      if (i) {
        CHECK(canvas_fb != prior && canvas_fb2 == prior);
        scroll_compare(labels[i], fb, refs[i], scale, 0);
        free(refs[i]);
      }
    }
  }
}

static void pff_round_rect(float *d, double x, double y, double w, double h, double r, double cr, double cg, double cb,
                           double cw, double ch) {
  rect_at(d, x, y, w, h, 0, cr, cg, cb, 0, cw, ch);
  d[4] = (float)r;
  d[36] = d[37] = d[38] = d[39] = (float)r;
}

static void pff_shadow(float *d, double x, double y, double w, double h, double r, double blur, double a, double cw,
                       double ch) {
  memset(d, 0, MB_INST * sizeof(float));
  d[0] = (float)x;
  d[1] = (float)y;
  d[2] = (float)w;
  d[3] = (float)h;
  d[4] = (float)r;
  d[5] = 2.0f;
  d[7] = (float)blur;
  d[11] = (float)a;
  d[12] = 0.0f;
  d[18] = (float)cw;
  d[19] = (float)ch;
  d[36] = d[37] = d[38] = d[39] = (float)r;
}

typedef struct {
  mf_stats st;
  long panel_folds;
  uint32_t cand_scans;
  uint32_t shut_checks;
} pff_stats;

static unsigned char *pff_render(const float *a, int n, const double (*dirty)[4], int nd, double r, double g, double b,
                                 int m_off, int p_off, int warm_first, pff_stats *out) {
  int was_m = main_floor_off, was_p = panel_floor_off;
  main_floor_off = m_off;
  panel_floor_off = p_off;
  if (warm_first) {
    gl_present(a, n, r, g, b);
    glFinish();
  }
  glass_forget();
  canvas_lost();
  gl_adaptive_reset();
  dirty_told = dirty_whole = dirty_n = 0;
  if (dirty && nd > 0) {
    gl_present(a, n, r, g, b);
    gl_dirty_add(0.0, cur_h - 2.0, 2.0, 2.0);
    gl_present(a, n, r, g, b);
  }
  gl_gpu_stages_enable(1, test_gs_proc);
  glFinish();
  gs_poll();
  long p0 = main_floor_passes, s0 = main_floor_skipped, f0 = main_floor_folds, pf0 = panel_floor_folds;
  uint32_t cs0 = panel_floor_cand_scans, sh0 = panel_floor_shut_checks;
  int d0 = instanced_draws;
  gs.cover_u = -1.0;
  gs.cover_g = 0.0;
  if (dirty && nd > 0) {
    for (int i = 0; i < nd; i++) gl_dirty_add(dirty[i][0], dirty[i][1], dirty[i][2], dirty[i][3]);
  }
  gl_present(a, n, r, g, b);
  out->st.passes = main_floor_passes - p0;
  out->st.skipped = main_floor_skipped - s0;
  out->st.folds = main_floor_folds - f0;
  out->panel_folds = panel_floor_folds - pf0;
  out->cand_scans = panel_floor_cand_scans - cs0;
  out->shut_checks = panel_floor_shut_checks - sh0;
  out->st.draws = instanced_draws - d0;
  out->st.mpx = gs.ok > 0 && gs.cover_u >= 0.0 ? gs.cover_u + gs.cover_g : -1.0;
  out->st.missing = encode_missing;
  out->st.pics_missing = pictures_missing;
  glFinish();
  gs_poll();
  double drop[22];
  gl_gpu_stages_take(drop);
  gl_gpu_stages_enable(0, NULL);
  main_floor_off = was_m;
  panel_floor_off = was_p;
  return pixels_of_fb(target_fb);
}

static int pff_build_page(float *a, double W, double H, int dark, int with_border, int ground_matches_clear,
                          double *cr, double *cg, double *cb) {
  double gr = dark ? 0.06 : 0.96, gg = dark ? 0.06 : 0.96, gb = dark ? 0.07 : 0.96;
  double sr = dark ? 0.10 : 0.92, sg = dark ? 0.10 : 0.92, sb = dark ? 0.12 : 0.93;
  double pr = dark ? 0.12 : 1.00, pg = dark ? 0.12 : 1.00, pb = dark ? 0.14 : 1.00;
  *cr = ground_matches_clear ? gr : (dark ? 0.0 : 0.80);
  *cg = ground_matches_clear ? gg : (dark ? 0.0 : 0.82);
  *cb = ground_matches_clear ? gb : (dark ? 0.0 : 0.85);
  int n = 0;
  rect_at(a + n++ * MB_INST, 0, 0, W, H, 0, gr, gg, gb, 0, W, H);
  // Shadow placed before peeking sidebars so mb_bands alone cannot pair it with the main panel.
  pff_shadow(a + n++ * MB_INST, 64, 6, 564, 751, 16, 14, dark ? 0.45 : 0.14, W, H);
  pff_round_rect(a + n++ * MB_INST, 4, 6, 54, 751, 16, sr, sg, sb, W, H);
  pff_round_rect(a + n++ * MB_INST, 634, 6, 54, 751, 16, sr, sg, sb, W, H);
  float *mp = a + n++ * MB_INST;
  pff_round_rect(mp, 64, 6, 564, 751, 16, pr, pg, pb, W, H);
  if (with_border) {
    mp[6] = 1.0f;
    mp[12] = dark ? 0.25f : 0.80f;
    mp[13] = dark ? 0.25f : 0.80f;
    mp[14] = dark ? 0.28f : 0.82f;
    mp[15] = with_border == 2 ? 0.5f : (with_border == 3 ? -1.0f : 1.0f);
  }
  for (int i = 0; i < 14; i++) {
    pff_round_rect(a + n++ * MB_INST, 88, 28 + 48 * i, 420, 28, 6,
                   dark ? 0.18 : 0.94, dark ? 0.19 : 0.95, dark ? 0.22 : 0.97, W, H);
  }
  return n;
}

static int pff_build_side(float *a, double W, double H, int same_color, double *cr, double *cg, double *cb) {
  *cr = 0.96; *cg = 0.96; *cb = 0.96;
  int n = 0;
  rect_at(a + n++ * MB_INST, 0, 0, W, H, 0, 0.96, 0.96, 0.96, 0, W, H);
  pff_shadow(a + n++ * MB_INST, 6, 6, 290, 751, 16, 12, 0.12, W, H);
  pff_round_rect(a + n++ * MB_INST, 6, 6, 290, 751, 16,
                 same_color ? 1.0 : 0.92, same_color ? 1.0 : 0.93, same_color ? 1.0 : 0.95, W, H);
  pff_shadow(a + n++ * MB_INST, 302, 6, 384, 751, 16, 14, 0.14, W, H);
  pff_round_rect(a + n++ * MB_INST, 302, 6, 384, 751, 16, 1.0, 1.0, 1.0, W, H);
  for (int i = 0; i < 14; i++) {
    rect_at(a + n++ * MB_INST, 324, 28 + 48 * i, 320, 20, 0, 0.90, 0.91, 0.93, 0, W, H);
  }
  return n;
}

static void panel_floor_fold_test(void) {
  // (run alone, nothing before it has made the two programs a fold needs)
  ensure_prog_rect_impl(0);
  ensure_prog_flat_impl(0);
  int f0 = failed;
  int save_fb_w = fb_w, save_fb_h = fb_h, save_off = offscreen, save_over = over_other;
  double save_w = cur_w, save_h = cur_h, save_sc = cur_scale;
  GLuint save_target = target_fb;
  offscreen = 0;
  over_other = 0;

  // 1. Multi-panel 692x763 page and side scenes across DPRs, themes, borders, and exact/rounded surface sizes.
  const struct {
    const char *name;
    double scale;
    int round_fb;
    int dark;
    int border;
    int ground_match;
    int mode; // 0: page, 1: side same color, 2: side diff color
    double min_drop;
  } cases[] = {
      {"page_3x_light", 3.0, 0, 0, 0, 1, 0, 40.0},
      {"page_3x_dark_border", 3.0, 0, 1, 1, 1, 0, 40.0},
      {"page_3x_light_ground_diff", 3.0, 0, 0, 2, 0, 0, 40.0},
      {"page_3x_cutout_border", 3.0, 0, 0, 3, 1, 0, 40.0},
      {"page_2.625x_light", 2.625, 0, 0, 1, 1, 0, 40.0},
      {"page_2.625x_rounded_fb", 2.625, 1, 0, 1, 1, 0, 40.0},
      {"page_3.077x_dark", 3.077, 0, 1, 1, 1, 0, 40.0},
      {"page_3.077x_rounded_fb", 3.077, 1, 1, 1, 1, 0, 40.0},
      {"side_same_3x", 3.0, 0, 0, 0, 1, 1, 30.0},
      {"side_diff_3x", 3.0, 0, 0, 0, 1, 2, 30.0},
      {"side_diff_2.625x", 2.625, 0, 0, 0, 1, 2, 30.0},
      {"side_same_3.077x", 3.077, 0, 0, 0, 1, 1, 30.0},
  };
  float a[48 * MB_INST];
  for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ci++) {
    mb_render_trim();
    const double W = 692.0, H = 763.0;
    cur_scale = cases[ci].scale;
    if (cases[ci].round_fb) {
      fb_w = (int)floor(W * cur_scale + 0.5);
      fb_h = (int)floor(H * cur_scale + 0.5);
      cur_w = W;
      cur_h = H;
    } else {
      fb_w = (int)floor(W * cur_scale + 0.5);
      fb_h = (int)floor(H * cur_scale + 0.5);
      cur_w = (double)fb_w / cur_scale;
      cur_h = (double)fb_h / cur_scale;
    }
    GLuint tex = 0, fb = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    target_fb = fb;

    double cr, cg, cb;
    double ground_w = cases[ci].round_fb ? fmax(cur_w, (double)fb_w / cur_scale) : cur_w;
    double ground_h = cases[ci].round_fb ? fmax(cur_h, (double)fb_h / cur_scale) : cur_h;
    int n = cases[ci].mode == 0 ? pff_build_page(a, ground_w, ground_h, cases[ci].dark, cases[ci].border,
                                                 cases[ci].ground_match, &cr, &cg, &cb)
                                : pff_build_side(a, ground_w, ground_h, cases[ci].mode == 1, &cr, &cg, &cb);
    if (cases[ci].round_fb) {
      // Keep the outer ground covering the rounded pixel extent while the inner panels sit at logical coordinates.
      a[2] = (float)ground_w;
      a[3] = (float)ground_h;
      a[18] = (float)ground_w;
      a[19] = (float)ground_h;
    }
    pff_stats ref_s, base_s, opt_s;
    unsigned char *ref = pff_render(a, n, NULL, 0, cr, cg, cb, 1, 1, 1, &ref_s);
    unsigned char *base = pff_render(a, n, NULL, 0, cr, cg, cb, 0, 1, 1, &base_s);
    unsigned char *opt = pff_render(a, n, NULL, 0, cr, cg, cb, 0, 0, 1, &opt_s);
    int diff = max_pixel_diff(ref, opt, (size_t)fb_w * (size_t)fb_h * 4u);
    int diff_base = max_pixel_diff(ref, base, (size_t)fb_w * (size_t)fb_h * 4u);
    double drop = (base_s.st.mpx > 0.0 && opt_s.st.mpx >= 0.0)
                      ? (base_s.st.mpx - opt_s.st.mpx) * 100.0 / base_s.st.mpx
                      : -1.0;
    printf("gles_render: panel_floor_fold %s: folds=%ld base_mpx=%.4f opt_mpx=%.4f drop=%.1f%% diff=%d diff_base=%d\n",
           cases[ci].name, opt_s.panel_folds, base_s.st.mpx, opt_s.st.mpx, drop, diff, diff_base);
    CHECK(diff == 0 && diff_base == 0);
    CHECK(opt_s.panel_folds == 1 && base_s.panel_folds == 0);
    if (base_s.st.mpx > 0.0) CHECK(drop >= cases[ci].min_drop);
    free(ref);
    free(base);
    free(opt);
    glDeleteFramebuffers(1, &fb);
    glDeleteTextures(1, &tex);
  }

  // 2. Special positive cases and full guard matrix on 692x763 at 2.0x (fast llvmpipe).
  mb_render_trim();
  cur_scale = 2.0;
  fb_w = 1384;
  fb_h = 1526;
  cur_w = 692.0;
  cur_h = 763.0;
  GLuint tex = 0, fb = 0;
  glGenTextures(1, &tex);
  glBindTexture(GL_TEXTURE_2D, tex);
  glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
  glGenFramebuffers(1, &fb);
  glBindFramebuffer(GL_FRAMEBUFFER, fb);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
  CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
  target_fb = fb;

  // 2a. floor_i > 0: covered rect before fullscreen ground #1.
  {
    double cr, cg, cb;
    int n = pff_build_page(a + MB_INST, cur_w, cur_h, 0, 1, 1, &cr, &cg, &cb);
    rect_at(a, 0, 0, cur_w, cur_h, 0, 0.2, 0.4, 0.8, 0, cur_w, cur_h);
    n += 1;
    pff_stats ref_s, opt_s;
    unsigned char *ref = pff_render(a, n, NULL, 0, cr, cg, cb, 1, 1, 1, &ref_s);
    unsigned char *opt = pff_render(a, n, NULL, 0, cr, cg, cb, 0, 0, 1, &opt_s);
    int diff = max_pixel_diff(ref, opt, (size_t)fb_w * (size_t)fb_h * 4u);
    CHECK(diff == 0 && opt_s.panel_folds == 1 && opt_s.st.skipped == 1);
    free(ref);
    free(opt);
  }

  // 2b. Non-overlapping glyph in peeking sidebar (clipped to x <= 60) must still allow main panel fold.
  {
    double cr, cg, cb;
    int n = pff_build_page(a, cur_w, cur_h, 0, 0, 1, &cr, &cg, &cb);
    memmove(a + 5 * MB_INST, a + 4 * MB_INST, sizeof(float) * MB_INST * (size_t)(n - 4));
    float *glp = a + 4 * MB_INST;
    rect_at(glp, 12, 40, 36, 14, 1, 0.1, 0.1, 0.1, 0, cur_w, cur_h);
    glp[18] = 60.0f;
    glp[14] = 0.05f; glp[15] = 0.05f;
    n++;
    pff_stats ref_s, opt_s;
    unsigned char *ref = pff_render(a, n, NULL, 0, cr, cg, cb, 1, 1, 1, &ref_s);
    unsigned char *opt = pff_render(a, n, NULL, 0, cr, cg, cb, 0, 0, 1, &opt_s);
    int diff = max_pixel_diff(ref, opt, (size_t)fb_w * (size_t)fb_h * 4u);
    CHECK(diff == 0 && opt_s.panel_folds == 1);
    free(ref);
    free(opt);
  }

  // 2c. Overlapping panels (#2 behind #4): picks larger #4 and still matches bit-for-bit.
  {
    double cr, cg, cb;
    int n = pff_build_page(a, cur_w, cur_h, 0, 0, 1, &cr, &cg, &cb);
    pff_round_rect(a + 2 * MB_INST, 4, 6, 300, 751, 16, 0.85, 0.87, 0.90, cur_w, cur_h);
    pff_stats ref_s, opt_s;
    unsigned char *ref = pff_render(a, n, NULL, 0, cr, cg, cb, 1, 1, 1, &ref_s);
    unsigned char *opt = pff_render(a, n, NULL, 0, cr, cg, cb, 0, 0, 1, &opt_s);
    int diff = max_pixel_diff(ref, opt, (size_t)fb_w * (size_t)fb_h * 4u);
    CHECK(diff == 0 && opt_s.panel_folds == 1);
    free(ref);
    free(opt);
  }

  // 2d. Glass AFTER folded panel captures the folded panel cleanly.
  {
    double cr, cg, cb;
    int n = pff_build_page(a, cur_w, cur_h, 0, 0, 1, &cr, &cg, &cb);
    liquid_at(a + n * MB_INST, 120, 40, 120, 40, 20, -110, cur_w, cur_h, 0);
    a[n * MB_INST + 15] = 1.0f;
    n++;
    pff_stats ref_s, opt_s;
    unsigned char *ref = pff_render(a, n, NULL, 0, cr, cg, cb, 1, 1, 1, &ref_s);
    unsigned char *opt = pff_render(a, n, NULL, 0, cr, cg, cb, 0, 0, 1, &opt_s);
    int diff = max_pixel_diff(ref, opt, (size_t)fb_w * (size_t)fb_h * 4u);
    CHECK(diff == 0 && opt_s.panel_folds == 1);
    free(ref);
    free(opt);
  }

  // 2e. Five disjoint panels (> MB_PANEL_MAX = 4): caps cleanly and matches bit-for-bit.
  {
    int n = 0;
    rect_at(a + n++ * MB_INST, 0, 0, cur_w, cur_h, 0, 0.96, 0.96, 0.96, 0, cur_w, cur_h);
    double pw = 128.0;
    for (int i = 0; i < 5; i++) {
      pff_round_rect(a + n++ * MB_INST, 8.0 + i * 136.0, 6.0, pw, 751.0, 12.0, 1.0, 1.0, 1.0, cur_w, cur_h);
    }
    for (int i = 0; i < 12; i++) rect_at(a + n++ * MB_INST, 20, 20 + 20 * i, 60, 10, 0, 0.2, 0.2, 0.2, 0, cur_w, cur_h);
    pff_stats ref_s, opt_s;
    unsigned char *ref = pff_render(a, n, NULL, 0, 0.96, 0.96, 0.96, 1, 1, 1, &ref_s);
    unsigned char *opt = pff_render(a, n, NULL, 0, 0.96, 0.96, 0.96, 0, 0, 1, &opt_s);
    int diff = max_pixel_diff(ref, opt, (size_t)fb_w * (size_t)fb_h * 4u);
    CHECK(diff == 0 && opt_s.panel_folds == 1);
    free(ref);
    free(opt);
  }

  // 2f. Dual panels straddling 0.5 (127.5/255) by 8e-7f must NOT be merged into one glClearColor.
  {
    const float c_lo = 0.4999996f, c_hi = 0.5000004f;
    double cr, cg, cb;
    int n = pff_build_side(a, cur_w, cur_h, 0, &cr, &cg, &cb);
    pff_round_rect(a + 2 * MB_INST, 6, 6, 290, 751, 16, c_hi, c_hi, c_hi, cur_w, cur_h);
    pff_round_rect(a + 4 * MB_INST, 302, 6, 384, 751, 16, c_hi, c_hi, c_hi, cur_w, cur_h);
    pff_stats same_s, ref_s, opt_s;
    unsigned char *same = pff_render(a, n, NULL, 0, cr, cg, cb, 0, 0, 1, &same_s);
    pff_round_rect(a + 2 * MB_INST, 6, 6, 290, 751, 16, c_lo, c_lo, c_lo, cur_w, cur_h);
    unsigned char *ref = pff_render(a, n, NULL, 0, cr, cg, cb, 1, 1, 1, &ref_s);
    unsigned char *opt = pff_render(a, n, NULL, 0, cr, cg, cb, 0, 0, 1, &opt_s);
    int diff = max_pixel_diff(ref, opt, (size_t)fb_w * (size_t)fb_h * 4u);
    CHECK(diff == 0 && same_s.panel_folds == 1 && opt_s.panel_folds == 1);
    CHECK(opt_s.st.mpx > same_s.st.mpx + 0.5);
    free(same);
    free(ref);
    free(opt);
  }

  // 2g. Leading redundant clear rects with alpha drift in [floor_i, red_start) must reject panel fold.
  {
    double cr, cg, cb;
    int n = pff_build_page(a + MB_INST, cur_w, cur_h, 0, 0, 1, &cr, &cg, &cb);
    rect_at(a, 0, 0, cur_w, cur_h, 0, cr, cg, cb, 0, cur_w, cur_h);
    a[1 * MB_INST + 11] = 0.9999995f;
    n += 1;
    pff_stats ref_s, opt_s;
    unsigned char *ref = pff_render(a, n, NULL, 0, cr, cg, cb, 1, 1, 1, &ref_s);
    unsigned char *opt = pff_render(a, n, NULL, 0, cr, cg, cb, 0, 0, 1, &opt_s);
    int diff = max_pixel_diff(ref, opt, (size_t)fb_w * (size_t)fb_h * 4u);
    CHECK(diff == 0 && opt_s.panel_folds == 0);
    free(ref);
    free(opt);
  }

  // 2h. Disjoint small rects in peeking sidebar before main panel stay batched in draw_run.
  {
    double cr, cg, cb;
    int n1 = pff_build_page(a, cur_w, cur_h, 0, 0, 1, &cr, &cg, &cb);
    memmove(a + 5 * MB_INST, a + 4 * MB_INST, sizeof(float) * MB_INST * (size_t)(n1 - 4));
    rect_at(a + 4 * MB_INST, 14, 24, 20, 12, 0, 0.3, 0.35, 0.4, 0, cur_w, cur_h);
    n1 += 1;
    pff_stats ref1_s, opt1_s;
    unsigned char *ref1 = pff_render(a, n1, NULL, 0, cr, cg, cb, 1, 1, 1, &ref1_s);
    unsigned char *opt1 = pff_render(a, n1, NULL, 0, cr, cg, cb, 0, 0, 1, &opt1_s);
    int diff1 = max_pixel_diff(ref1, opt1, (size_t)fb_w * (size_t)fb_h * 4u);

    int n8 = pff_build_page(a, cur_w, cur_h, 0, 0, 1, &cr, &cg, &cb);
    memmove(a + 12 * MB_INST, a + 4 * MB_INST, sizeof(float) * MB_INST * (size_t)(n8 - 4));
    for (int i = 0; i < 8; i++) {
      rect_at(a + (4 + i) * MB_INST, 14, 24 + 28 * i, 20, 12, 0, 0.3, 0.35, 0.4, 0, cur_w, cur_h);
    }
    n8 += 8;
    pff_stats ref8_s, opt8_s;
    unsigned char *ref8 = pff_render(a, n8, NULL, 0, cr, cg, cb, 1, 1, 1, &ref8_s);
    unsigned char *opt8 = pff_render(a, n8, NULL, 0, cr, cg, cb, 0, 0, 1, &opt8_s);
    int diff8 = max_pixel_diff(ref8, opt8, (size_t)fb_w * (size_t)fb_h * 4u);
    CHECK(diff1 == 0 && diff8 == 0 && opt1_s.panel_folds == 1 && opt8_s.panel_folds == 1);
    CHECK(opt8_s.st.draws == opt1_s.st.draws);
    free(ref1);
    free(opt1);
    free(ref8);
    free(opt8);
  }

  // 3. Negative / guard cases (must NOT fold and must match main_floor_off=1 bit-for-bit).
  const char *guard_names[] = {
      "frosted_before", "liquid_before", "translucent_panel", "rotated_panel", "neg_outer_clip",
      "fade_panel", "over_other", "soft_keyboard_vy0", "partial_redraw", "glyph_overlap",
      "small_panel", "rotated_before", "neg_shadow_blur", "adaptive_panel_slot23", "hdr_panel_color",
      "cold_no_prog_flat",
  };
  for (int g = 0; g < 16; g++) {
    double cr, cg, cb;
    int n = pff_build_page(a, cur_w, cur_h, 0, 0, 1, &cr, &cg, &cb);
    double dirty[1][4] = {{100, 100, 200, 200}};
    int nd = 0;
    int warm = 1;
    over_other = 0;
    cur_h = 763.0;
    switch (g) {
      case 0: // frosted glass before panel
        memmove(a + 4 * MB_INST, a + 3 * MB_INST, sizeof(float) * MB_INST * (size_t)(n - 3));
        prog_top_at(a + 3 * MB_INST, 0, 200, 40, -111, cur_w, cur_h);
        n++;
        break;
      case 1: // liquid glass before panel
        memmove(a + 4 * MB_INST, a + 3 * MB_INST, sizeof(float) * MB_INST * (size_t)(n - 3));
        liquid_at(a + 3 * MB_INST, 8, 8, 48, 30, 15, -112, cur_w, cur_h, 0);
        a[3 * MB_INST + 15] = 1.0f;
        n++;
        break;
      case 2: // translucent panel
        a[4 * MB_INST + 11] = 0.92f;
        break;
      case 3: // rotated panel
        a[4 * MB_INST + 32] = 0.12f;
        a[4 * MB_INST + 33] = 346.0f;
        a[4 * MB_INST + 34] = 381.0f;
        break;
      case 4: // negative outer rounded clip
        a[4 * MB_INST + 40] = 80.0f; a[4 * MB_INST + 41] = 80.0f;
        a[4 * MB_INST + 42] = 160.0f; a[4 * MB_INST + 43] = 160.0f;
        a[4 * MB_INST + 44] = -8.0f; a[4 * MB_INST + 45] = -8.0f;
        a[4 * MB_INST + 46] = -8.0f; a[4 * MB_INST + 47] = -8.0f;
        break;
      case 5: // fade on panel
        a[4 * MB_INST + 52] = 600.0f;
        a[4 * MB_INST + 53] = 40.0f;
        break;
      case 6: // over_other=1
        over_other = 1;
        break;
      case 7: // vy0 != 0 (soft keyboard shrinks viewport height)
        cur_h = 500.0;
        break;
      case 8: // is_partial=1
        nd = 1;
        break;
      case 9: // non-bandable glyph overlapping F_p
        memmove(a + 5 * MB_INST, a + 4 * MB_INST, sizeof(float) * MB_INST * (size_t)(n - 4));
        rect_at(a + 4 * MB_INST, 120, 100, 40, 18, 1, 0.2, 0.2, 0.2, 0, cur_w, cur_h);
        a[4 * MB_INST + 14] = 0.05f; a[4 * MB_INST + 15] = 0.05f;
        n++;
        break;
      case 10: // small panel (unprofitable vs #0 floor_fold)
        pff_round_rect(a + 4 * MB_INST, 200, 200, 220, 260, 16, 1.0, 1.0, 1.0, cur_w, cur_h);
        pff_round_rect(a + 2 * MB_INST, 4, 6, 40, 120, 12, 0.92, 0.92, 0.93, cur_w, cur_h);
        pff_round_rect(a + 3 * MB_INST, 648, 6, 40, 120, 12, 0.92, 0.92, 0.93, cur_w, cur_h);
        cr = 0.80; cg = 0.82; cb = 0.85; // force #0 to stay on existing main_floor_folds
        break;
      case 11: // rotated non-panel instance before panel
        a[2 * MB_INST + 32] = 0.2f;
        a[2 * MB_INST + 33] = 30.0f;
        a[2 * MB_INST + 34] = 300.0f;
        break;
      case 12: // negative shadow blur before panel
        a[1 * MB_INST + 7] = -4.0f;
        break;
      case 13: // panel with adaptive/notch metadata in slot 23
        a[4 * MB_INST + 23] = 1.0f;
        break;
      case 14: // HDR panel color outside [0, 1]
        a[4 * MB_INST + 8] = 1.2f;
        break;
      case 15: // cold context without prog_flat compiled yet (tiny frame <= MB_TINY_FRAME_PIECES)
        gl_set_prog_cache_dir(NULL);
        gl_setup();
        n = 5;
        warm = 0;
        break;
    }
    pff_stats ref_s, opt_s;
    unsigned char *ref = pff_render(a, n, nd ? dirty : NULL, nd, cr, cg, cb, 1, 1, warm, &ref_s);
    unsigned char *opt = pff_render(a, n, nd ? dirty : NULL, nd, cr, cg, cb, 0, 0, warm, &opt_s);
    int diff = max_pixel_diff(ref, opt, (size_t)fb_w * (size_t)fb_h * 4u);
    if (diff != 0 || opt_s.panel_folds != 0) {
      fprintf(stderr, "gles_render_test: panel_floor_fold guard %s: folds=%ld diff=%d\n",
              guard_names[g], opt_s.panel_folds, diff);
      failed = 1;
    }
    if (g == 10) CHECK(opt_s.st.folds == 1);
    if (g == 15) {
      CHECK(prog_flat == 0 && prog_rect == 0);
      ensure_prog_flat_impl(2);
      ensure_prog_rect_impl(2);
      CHECK(prog_flat == 0 && prog_rect == 0);
      gl_setup();
      pff_stats warm_s;
      unsigned char *wref = pff_render(a, 5, NULL, 0, cr, cg, cb, 0, 0, 1, &warm_s);
      free(wref);
    }
    free(ref);
    free(opt);
    over_other = 0;
    cur_h = 763.0;
  }

  // 4. Negative-width/negative-height non-bandable instances touching or outside a panel hole (768x512 @1x).
  {
    mb_render_trim();
    cur_scale = 1.0;
    fb_w = 768;
    fb_h = 512;
    cur_w = 768.0;
    cur_h = 512.0;
    GLuint nt = 0, nf = 0;
    glGenTextures(1, &nt);
    glBindTexture(GL_TEXTURE_2D, nt);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
    glGenFramebuffers(1, &nf);
    glBindFramebuffer(GL_FRAMEBUFFER, nf);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, nt, 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    target_fb = nf;

    const double cr = 0.11, cg = 0.29, cb = 0.68;
    float s[3 * MB_INST];
    ensure_prog_flat_impl(0);

    // 4a. Minimal 3-instance negative-width kind 10 segment touching left edge of hole [54, 746) x [25, 479).
    {
      memset(s, 0, sizeof s);
      rect_at(s, 0, 0, cur_w, cur_h, 0, cr, cg, cb, 0, cur_w, cur_h);
      rect_at(s + MB_INST, 55, 124, -18, 14, 10, 0.07, 0.95, 0.04, 0, cur_w, cur_h);
      s[MB_INST + 4] = 9.0f;
      s[MB_INST + 12] = 0.0f; s[MB_INST + 13] = 0.5f; s[MB_INST + 14] = 1.0f; s[MB_INST + 15] = 0.5f;
      pff_round_rect(s + 2 * MB_INST, 52, 10, 696, 484, 10, 0.95, 0.95, 0.96, cur_w, cur_h);
      pff_stats ref_s, off_s, opt_s;
      unsigned char *ref = pff_render(s, 3, NULL, 0, cr, cg, cb, 1, 1, 1, &ref_s);
      unsigned char *off = pff_render(s, 3, NULL, 0, cr, cg, cb, 0, 1, 1, &off_s);
      unsigned char *opt = pff_render(s, 3, NULL, 0, cr, cg, cb, 0, 0, 1, &opt_s);
      int d_ref = max_pixel_diff(ref, opt, (size_t)fb_w * (size_t)fb_h * 4u);
      int d_off = max_pixel_diff(off, opt, (size_t)fb_w * (size_t)fb_h * 4u);
      if (d_ref != 0 || d_off != 0 || opt_s.panel_folds != 0) {
        fprintf(stderr, "gles_render_test: panel_floor_fold neg-w line repro: folds=%ld d_ref=%d d_off=%d\n",
                opt_s.panel_folds, d_ref, d_off);
        failed = 1;
      }
      free(ref);
      free(off);
      free(opt);
    }

    // 4b. Matrix across reachable non-bandable kinds (1, 3, 4, 10, 11, 16, 18) for touching and outside cases.
    const int nb_kinds[] = {1, 3, 4, 10, 11, 16, 18};
    const struct {
      const char *name;
      double x, y, w, h;
      int expect_fold;
    } nb_pos[] = {
        {"left_neg_w", 55, 124, -18, 14, 0},
        {"right_neg_w", 763, 124, -18, 14, 0},
        {"top_neg_h", 200, 26, 20, -18, 0},
        {"bot_neg_h", 200, 496, 20, -18, 0},
        {"outside_neg_wh", 28, 124, -18, -14, 1},
    };
    for (size_t ki = 0; ki < sizeof(nb_kinds) / sizeof(nb_kinds[0]); ki++) {
      int kind = nb_kinds[ki];
      for (size_t pi = 0; pi < sizeof(nb_pos) / sizeof(nb_pos[0]); pi++) {
        memset(s, 0, sizeof s);
        rect_at(s, 0, 0, cur_w, cur_h, 0, cr, cg, cb, 0, cur_w, cur_h);
        rect_at(s + MB_INST, nb_pos[pi].x, nb_pos[pi].y, nb_pos[pi].w, nb_pos[pi].h,
                kind, 0.07, 0.95, 0.04, 0, cur_w, cur_h);
        if (kind == 10) {
          s[MB_INST + 4] = 9.0f;
          s[MB_INST + 12] = 0.0f; s[MB_INST + 13] = 0.5f; s[MB_INST + 14] = 1.0f; s[MB_INST + 15] = 0.5f;
        } else if (kind == 1 || kind == 3 || kind == 11) {
          s[MB_INST + 14] = 0.05f; s[MB_INST + 15] = 0.05f;
        }
        pff_round_rect(s + 2 * MB_INST, 52, 10, 696, 484, 10, 0.95, 0.95, 0.96, cur_w, cur_h);
        pff_stats off_s, opt_s;
        unsigned char *off = pff_render(s, 3, NULL, 0, cr, cg, cb, 0, 1, 1, &off_s);
        unsigned char *opt = pff_render(s, 3, NULL, 0, cr, cg, cb, 0, 0, 1, &opt_s);
        int diff = max_pixel_diff(off, opt, (size_t)fb_w * (size_t)fb_h * 4u);
        if (diff != 0 || opt_s.panel_folds != nb_pos[pi].expect_fold) {
          fprintf(stderr, "gles_render_test: panel_floor_fold kind=%d %s: folds=%ld expect=%d diff=%d\n",
                  kind, nb_pos[pi].name, opt_s.panel_folds, nb_pos[pi].expect_fold, diff);
          failed = 1;
        }
        free(off);
        free(opt);
      }
    }

    mb_render_trim();
    glDeleteFramebuffers(1, &nf);
    glDeleteTextures(1, &nt);
  }

  // 5. Additional guard and parity regressions.
  {
    mb_render_trim();
    const double W = 692.0, H = 763.0;
    cur_scale = 2.0;
    fb_w = 1384;
    fb_h = 1526;
    cur_w = W;
    cur_h = H;
    GLuint nt = 0, nf = 0;
    glGenTextures(1, &nt);
    glBindTexture(GL_TEXTURE_2D, nt);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
    glGenFramebuffers(1, &nf);
    glBindFramebuffer(GL_FRAMEBUFFER, nf);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, nt, 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    target_fb = nf;
    ensure_prog_rect_impl(0);
    ensure_prog_flat_impl(0);

    // 5a. kind 17 (perspective quad) and unknown kind 99 touching hole must not fold.
    {
      double cr, cg, cb;
      int n = pff_build_page(a, W, H, 0, 0, 1, &cr, &cg, &cb);
      memmove(a + 5 * MB_INST, a + 4 * MB_INST, sizeof(float) * MB_INST * (size_t)(n - 4));
      float *p = a + 4 * MB_INST;
      memset(p, 0, sizeof(float) * MB_INST);
      p[0] = 100.0f; p[1] = 100.0f; p[2] = 60.0f; p[3] = 40.0f;
      p[5] = 17.0f;
      p[8] = 0.2f; p[9] = 0.5f; p[10] = 0.8f; p[11] = 1.0f;
      p[18] = (float)W; p[19] = (float)H;
      p[32] = 100.0f; p[33] = 100.0f; p[34] = 160.0f; p[35] = 100.0f;
      p[36] = 160.0f; p[37] = 140.0f; p[38] = 100.0f; p[39] = 140.0f;
      n++;
      pff_stats ref_s, opt_s;
      unsigned char *ref = pff_render(a, n, NULL, 0, cr, cg, cb, 1, 1, 1, &ref_s);
      unsigned char *opt = pff_render(a, n, NULL, 0, cr, cg, cb, 0, 0, 1, &opt_s);
      int diff = max_pixel_diff(ref, opt, (size_t)fb_w * (size_t)fb_h * 4u);
      CHECK(diff == 0 && opt_s.panel_folds == 0);
      free(ref);
      free(opt);

      n = pff_build_page(a, W, H, 0, 0, 1, &cr, &cg, &cb);
      memmove(a + 5 * MB_INST, a + 4 * MB_INST, sizeof(float) * MB_INST * (size_t)(n - 4));
      rect_at(a + 4 * MB_INST, 100, 100, 60, 40, 99, 0.2, 0.5, 0.8, 0, W, H);
      n++;
      ref = pff_render(a, n, NULL, 0, cr, cg, cb, 1, 1, 1, &ref_s);
      opt = pff_render(a, n, NULL, 0, cr, cg, cb, 0, 0, 1, &opt_s);
      diff = max_pixel_diff(ref, opt, (size_t)fb_w * (size_t)fb_h * 4u);
      CHECK(diff == 0 && opt_s.panel_folds == 0);
      free(ref);
      free(opt);
    }

    // 5b. inst_inked adaptive-ink instance covering boundary must not fold.
    {
      double cr, cg, cb;
      int n = pff_build_page(a, W, H, 0, 0, 1, &cr, &cg, &cb);
      memmove(a + 5 * MB_INST, a + 4 * MB_INST, sizeof(float) * MB_INST * (size_t)(n - 4));
      rect_at(a + 4 * MB_INST, 60, 100, 20, 16, 0, 0.1, 0.1, 0.1, 0, W, H);
      a[4 * MB_INST + 21] = 70.0f;
      a[4 * MB_INST + 22] = 108.0f;
      a[4 * MB_INST + 23] = 1.0f;
      n++;
      pff_stats ref_s, opt_s;
      unsigned char *ref = pff_render(a, n, NULL, 0, cr, cg, cb, 1, 1, 1, &ref_s);
      unsigned char *opt = pff_render(a, n, NULL, 0, cr, cg, cb, 0, 0, 1, &opt_s);
      int diff = max_pixel_diff(ref, opt, (size_t)fb_w * (size_t)fb_h * 4u);
      CHECK(diff == 0 && opt_s.panel_folds == 0);
      free(ref);
      free(opt);
    }

    // 5c. Stretched surface (fabs(fb_w - cur_w * cur_scale) > 0.5) must fall back without folding.
    {
      double cr, cg, cb;
      cur_w = W - 0.5;
      int n = pff_build_page(a, cur_w, cur_h, 0, 0, 1, &cr, &cg, &cb);
      pff_stats ref_s, opt_s;
      unsigned char *ref = pff_render(a, n, NULL, 0, cr, cg, cb, 1, 1, 1, &ref_s);
      unsigned char *opt = pff_render(a, n, NULL, 0, cr, cg, cb, 0, 0, 1, &opt_s);
      int diff = max_pixel_diff(ref, opt, (size_t)fb_w * (size_t)fb_h * 4u);
      CHECK(diff == 0 && opt_s.panel_folds == 0);
      free(ref);
      free(opt);
      cur_w = W;
    }

    // 5d. panel_hits_holes grow edge tolerance across plain rect (1pt), tail bubble (9pt), and shadow (3*blur+2pt).
    {
      typeof(panel_fold_state) saved_pf = panel_fold_state;
      int saved_blv = band_lv_on;
      band_lv_on = 0;
      memset(&panel_fold_state, 0, sizeof panel_fold_state);
      panel_fold_state.active = 1;
      panel_fold_state.n = 1;
      panel_fold_state.last_idx = 5;
      panel_fold_state.h[0].idx = 5;
      panel_fold_state.h[0].rect = mb_strip(200, 100, 400, 300);
      panel_fold_state.h[0].folded = 1;
      MBStrip to = mb_strip(0, 0, fb_w, fb_h);
      float inst[MB_INST];
      // Plain rect grow = 1pt (2px at 2x): right edge at x=99.5pt (199px + 2px > 200px hits), x=98.5pt (197px + 2px <= 200px misses).
      rect_at(inst, 79.5, 100, 20, 20, 0, 1, 0, 0, 0, W, H);
      CHECK(panel_hits_holes(1, inst, 0, 2.0f, to) == 1);
      rect_at(inst, 78.5, 100, 20, 20, 0, 1, 0, 0, 0, W, H);
      CHECK(panel_hits_holes(1, inst, 0, 2.0f, to) == 0);
      // Tail bubble grow = 9pt (18px at 2x): right edge at x=92pt (184px + 18px > 200px hits), x=90.5pt (181px + 18px <= 200px misses).
      rect_at(inst, 72.0, 100, 20, 20, 0, 1, 0, 0, 0, W, H);
      inst[23] = -1.0f;
      CHECK(panel_hits_holes(1, inst, 0, 2.0f, to) == 1);
      rect_at(inst, 70.5, 100, 20, 20, 0, 1, 0, 0, 0, W, H);
      inst[23] = -1.0f;
      CHECK(panel_hits_holes(1, inst, 0, 2.0f, to) == 0);
      // Shadow blur=4 -> grow = 14pt (28px at 2x): right edge at x=87pt (174px + 28px > 200px hits), x=85.5pt (171px + 28px <= 200px misses).
      pff_shadow(inst, 67.0, 100, 20, 20, 4, 4, 0.2, W, H);
      CHECK(panel_hits_holes(1, inst, 2, 2.0f, to) == 1);
      pff_shadow(inst, 65.5, 100, 20, 20, 4, 4, 0.2, W, H);
      CHECK(panel_hits_holes(1, inst, 2, 2.0f, to) == 0);
      panel_fold_state = saved_pf;
      band_lv_on = saved_blv;
    }

    // 5e. Inverted rounded clip box on earlier instance (both X and Y) and on candidate panel itself.
    {
      for (int ic = 0; ic < 4; ic++) {
        double cr = 0.0, cg = 0.0, cb = 0.0;
        int n = 0;
        rect_at(a + n++ * MB_INST, 0, 0, W, H, 0, 0.0, 0.0, 0.0, 0, W, H);
        if (ic < 2) {
          float *d = a + n++ * MB_INST;
          rect_at(d, 40, 100.5 - 2.5, 150, 5, 0, 1.0, 1.0, 1.0, 0, W, H);
          d[24] = d[25] = d[26] = d[27] = 8.0f;
          d[28] = d[29] = d[30] = d[31] = 1.0f;
          if (ic == 0) {
            d[60] = 30.0f; d[61] = 100.5f; d[62] = 198.0f; d[63] = 100.0f; // jb[63] < jb[61]
          } else {
            d[60] = 100.0f; d[61] = 100.0f; d[62] = 99.5f; d[63] = 105.0f; // jb[62] < jb[60]
          }
          d[16] = fminf(d[60], d[62]) - 1.0f; d[17] = fminf(d[61], d[63]) - 1.0f;
          d[18] = fmaxf(d[60], d[62]) + 1.0f; d[19] = fmaxf(d[61], d[63]) + 1.0f;
          pff_round_rect(a + n++ * MB_INST, 5, 5, 564, 751, 16, 0.0, 0.6, 0.0, W, H);
        } else {
          float *mp = a + n++ * MB_INST;
          pff_round_rect(mp, 64, 6, 564, 751, 16, 1.0, 1.0, 1.0, W, H);
          mp[24] = mp[25] = mp[26] = mp[27] = 8.0f;
          mp[28] = mp[29] = mp[30] = mp[31] = 1.0f;
          if (ic == 2) {
            mp[60] = 300.0f; mp[61] = 100.0f; mp[62] = 299.5f; mp[63] = 400.0f; // b[62] < b[60]
          } else {
            mp[60] = 100.0f; mp[61] = 300.0f; mp[62] = 400.0f; mp[63] = 299.5f; // b[63] < b[61]
          }
          mp[16] = 0.0f; mp[17] = 0.0f; mp[18] = (float)W; mp[19] = (float)H;
        }
        pff_stats ref_s, opt_s;
        unsigned char *ref = pff_render(a, n, NULL, 0, cr, cg, cb, 1, 1, 1, &ref_s);
        unsigned char *opt = pff_render(a, n, NULL, 0, cr, cg, cb, 0, 0, 1, &opt_s);
        int diff = max_pixel_diff(ref, opt, (size_t)fb_w * (size_t)fb_h * 4u);
        if (diff != 0 || opt_s.panel_folds != 0) {
          fprintf(stderr, "gles_render_test: panel_floor_fold inverted_rclip case=%d: folds=%ld diff=%d\n",
                  ic, opt_s.panel_folds, diff);
          failed = 1;
        }
        free(ref);
        free(opt);
      }
    }

    mb_render_trim();
    glDeleteFramebuffers(1, &nf);
    glDeleteTextures(1, &nt);
  }

  // 5f. Half-step ground colors (0.1f, 0.5f, 0.9f) across 1.5x, 2.625x, 3.0x DPR match bit-for-bit.
  {
    const float gcols[] = {0.1f, 0.5f, 0.9f};
    const double dprs[] = {1.5, 2.625, 3.0};
    for (size_t di = 0; di < sizeof(dprs) / sizeof(dprs[0]); di++) {
      mb_render_trim();
      cur_scale = dprs[di];
      fb_w = (int)floor(692.0 * cur_scale + 0.5);
      fb_h = (int)floor(763.0 * cur_scale + 0.5);
      cur_w = (double)fb_w / cur_scale;
      cur_h = (double)fb_h / cur_scale;
      GLuint nt = 0, nf = 0;
      glGenTextures(1, &nt);
      glBindTexture(GL_TEXTURE_2D, nt);
      glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
      glGenFramebuffers(1, &nf);
      glBindFramebuffer(GL_FRAMEBUFFER, nf);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, nt, 0);
      CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
      target_fb = nf;
      ensure_prog_rect_impl(0);
      ensure_prog_flat_impl(0);
      for (size_t ci = 0; ci < sizeof(gcols) / sizeof(gcols[0]); ci++) {
        float c = gcols[ci];
        int n = 0;
        rect_at(a + n++ * MB_INST, 0, 0, cur_w, cur_h, 0, c, c, c, 0, cur_w, cur_h);
        pff_shadow(a + n++ * MB_INST, 64, 6, 564, 751, 16, 14, 0.14, cur_w, cur_h);
        pff_round_rect(a + n++ * MB_INST, 64, 6, 564, 751, 16, 1.0, 1.0, 1.0, cur_w, cur_h);
        for (int i = 0; i < 6; i++)
          pff_round_rect(a + n++ * MB_INST, 88, 28 + 48 * i, 420, 28, 6, 0.94, 0.95, 0.97, cur_w, cur_h);
        pff_stats ref_s, off_s, opt_s;
        unsigned char *ref = pff_render(a, n, NULL, 0, c, c, c, 1, 1, 1, &ref_s);
        unsigned char *off = pff_render(a, n, NULL, 0, c, c, c, 0, 1, 1, &off_s);
        unsigned char *opt = pff_render(a, n, NULL, 0, c, c, c, 0, 0, 1, &opt_s);
        int d_ref = max_pixel_diff(ref, opt, (size_t)fb_w * (size_t)fb_h * 4u);
        int d_off = max_pixel_diff(off, opt, (size_t)fb_w * (size_t)fb_h * 4u);
        if (d_ref != 0 || d_off != 0 || opt_s.panel_folds != 1) {
          fprintf(stderr, "gles_render_test: panel_floor_fold half_step dpr=%.3f c=%.1f: folds=%ld d_ref=%d d_off=%d\n",
                  cur_scale, c, opt_s.panel_folds, d_ref, d_off);
          failed = 1;
        }
        free(ref);
        free(off);
        free(opt);
      }
      mb_render_trim();
      glDeleteFramebuffers(1, &nf);
      glDeleteTextures(1, &nt);
    }
  }

  // 5g. Opaque multi-row list page (non-foldable) guard: folds=0 diff=0.
  {
    mb_render_trim();
    cur_scale = 3.0;
    fb_w = 1080;
    fb_h = 2400;
    cur_w = (double)fb_w / cur_scale;
    cur_h = (double)fb_h / cur_scale;
    GLuint nt = 0, nf = 0;
    glGenTextures(1, &nt);
    glBindTexture(GL_TEXTURE_2D, nt);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
    glGenFramebuffers(1, &nf);
    glBindFramebuffer(GL_FRAMEBUFFER, nf);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, nt, 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    target_fb = nf;
    ensure_prog_rect_impl(0);
    ensure_prog_flat_impl(0);
    const int rows = 11, words = 20;
    float *la = (float *)malloc((size_t)(1 + rows * (1 + words)) * MB_INST * sizeof(float));
    CHECK(la != NULL);
    if (la) {
      int n = 0;
      rect_at(la + n++ * MB_INST, 0, 0, cur_w, cur_h, 0, 0.94, 0.94, 0.94, 0, cur_w, cur_h);
      for (int r = 0; r < rows; r++) {
        double y = 0.5 + r * 72.5;
        rect_at(la + n++ * MB_INST, 0, y, cur_w, 72.0, 0, 1.0, 1.0, 1.0, 0, cur_w, cur_h);
        for (int g = 0; g < words; g++) {
          float *wd = la + n++ * MB_INST;
          rect_at(wd, 8 + g * 16, y + 8, 12, 10, 1, 0.1, 0.1, 0.1, 0, cur_w, cur_h);
          wd[14] = 21.0f; wd[15] = 30.0f;
        }
      }
      pff_stats ref_s, opt_s;
      unsigned char *ref = pff_render(la, n, NULL, 0, 0.94, 0.94, 0.94, 1, 1, 1, &ref_s);
      unsigned char *opt = pff_render(la, n, NULL, 0, 0.94, 0.94, 0.94, 0, 0, 1, &opt_s);
      int diff = max_pixel_diff(ref, opt, (size_t)fb_w * (size_t)fb_h * 4u);
      CHECK(diff == 0 && opt_s.panel_folds == 0 && opt_s.cand_scans == 0);
      free(ref);
      free(opt);
      free(la);
    }
    mb_render_trim();
    glDeleteFramebuffers(1, &nf);
    glDeleteTextures(1, &nt);
  }

  // 5h. Notched panels (slots 21/22/23 non-zero) must not fold and must match main_floor_off=1.
  {
    mb_render_trim();
    cur_scale = 1.0;
    fb_w = 700;
    fb_h = 700;
    cur_w = 700.0;
    cur_h = 700.0;
    GLuint nt = 0, nf = 0;
    glGenTextures(1, &nt);
    glBindTexture(GL_TEXTURE_2D, nt);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
    glGenFramebuffers(1, &nf);
    glBindFramebuffer(GL_FRAMEBUFFER, nf);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, nt, 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    target_fb = nf;
    ensure_prog_rect_impl(0);
    ensure_prog_flat_impl(0);
    for (int nc_case = 0; nc_case < 5; nc_case++) {
      int n = 0;
      rect_at(a + n++ * MB_INST, 0, 0, cur_w, cur_h, 0, 0.25, 0.25, 0.25, 0, cur_w, cur_h);
      float *p = a + n++ * MB_INST;
      pff_round_rect(p, 9, 7, 680, 684, 14, 0.75, 0.75, 0.75, cur_w, cur_h);
      if (nc_case == 0) { p[21] = 6.0f; p[22] = 80.0f; p[23] = 10.0f; }
      else if (nc_case == 1) { p[21] = 6.0f; }
      else if (nc_case == 2) { p[22] = 80.0f; }
      else if (nc_case == 3) { p[23] = -1.0f; }
      else { p[23] = -3.0f; }
      rect_at(a + n++ * MB_INST, 30, 30, 50, 20, 0, 0.2, 0.3, 0.4, 0, cur_w, cur_h);
      pff_stats ref_s, opt_s;
      unsigned char *ref = pff_render(a, n, NULL, 0, 0.6, 0.6, 0.6, 1, 1, 1, &ref_s);
      unsigned char *opt = pff_render(a, n, NULL, 0, 0.6, 0.6, 0.6, 0, 0, 1, &opt_s);
      int diff = max_pixel_diff(ref, opt, (size_t)fb_w * (size_t)fb_h * 4u);
      CHECK(diff == 0 && opt_s.panel_folds == 0);
      free(ref);
      free(opt);
    }
    mb_render_trim();
    glDeleteFramebuffers(1, &nf);
    glDeleteTextures(1, &nt);
  }

  // 5i. Independent guards for each cost gate: most upper bound, more draw cost, and 8 * MB_BAND_COST net savings.
  {
    mb_render_trim();
    cur_scale = 1.0;
    fb_w = 1000;
    fb_h = 1000;
    cur_w = 1000.0;
    cur_h = 1000.0;
    GLuint nt = 0, nf = 0;
    glGenTextures(1, &nt);
    glBindTexture(GL_TEXTURE_2D, nt);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
    glGenFramebuffers(1, &nf);
    glBindFramebuffer(GL_FRAMEBUFFER, nf);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, nt, 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    target_fb = nf;
    ensure_prog_rect_impl(0);
    ensure_prog_flat_impl(0);

    // Passes at_best (padded box 722^2 * 2 - 1e6 > 8 * MB_BAND_COST) and single-panel floor, fails most (594^2 * 2 - 1e6 < 0).
    {
      int n = 0;
      rect_at(a + n++ * MB_INST, 0, 0, cur_w, cur_h, 0, 0.94, 0.94, 0.94, 0, cur_w, cur_h);
      pff_round_rect(a + n++ * MB_INST, 140, 140, 720, 720, 50, 1.0, 1.0, 1.0, cur_w, cur_h);
      pff_stats ref_s, opt_s;
      unsigned char *ref = pff_render(a, n, NULL, 0, 0.94, 0.94, 0.94, 1, 1, 1, &ref_s);
      unsigned char *opt = pff_render(a, n, NULL, 0, 0.94, 0.94, 0.94, 0, 0, 1, &opt_s);
      int diff = max_pixel_diff(ref, opt, (size_t)fb_w * (size_t)fb_h * 4u);
      CHECK(diff == 0 && opt_s.panel_folds == 0 && opt_s.cand_scans > 0 && opt_s.shut_checks == 0);
      free(ref);
      free(opt);
    }

    // Passes at_best, most, MB_STRIPS, and 8 * MB_BAND_COST (~137k > 32,768), fails more * MB_BAND_COST (44 * 4096 = 180,224).
    {
      int n = 0;
      rect_at(a + n++ * MB_INST, 0, 0, cur_w, cur_h, 0, 0.94, 0.94, 0.94, 0, cur_w, cur_h);
      for (int i = 0; i < 20; i++)
        rect_at(a + n++ * MB_INST, 180, 220 + i * 20, 800, 10, 0, 0.2, 0.4, 0.7, 0, cur_w, cur_h);
      pff_round_rect(a + n++ * MB_INST, 200, 200, 760, 760, 2, 1.0, 1.0, 1.0, cur_w, cur_h);
      pff_stats ref_s, opt_s;
      unsigned char *ref = pff_render(a, n, NULL, 0, 0.94, 0.94, 0.94, 1, 1, 1, &ref_s);
      unsigned char *opt = pff_render(a, n, NULL, 0, 0.94, 0.94, 0.94, 0, 0, 1, &opt_s);
      int diff = max_pixel_diff(ref, opt, (size_t)fb_w * (size_t)fb_h * 4u);
      CHECK(diff == 0 && opt_s.panel_folds == 0 && opt_s.shut_checks > 0);
      free(ref);
      free(opt);
    }

    // Passes at_best, most, and more (more == 0), fails 0 < best_saved - ground_rem_px (21,000) <= 8 * MB_BAND_COST (32,768).
    {
      int n = 0;
      rect_at(a + n++ * MB_INST, 0, 0, cur_w, cur_h, 0, 0.94, 0.94, 0.94, 0, cur_w, cur_h);
      pff_round_rect(a + n++ * MB_INST, -10, -10, 1020, 362, 4, 0.8, 0.2, 0.2, cur_w, cur_h);
      pff_round_rect(a + n++ * MB_INST, -10, 668, 1020, 360, 4, 0.2, 0.8, 0.2, cur_w, cur_h);
      pff_stats ref_s, opt_s;
      unsigned char *ref = pff_render(a, n, NULL, 0, 0.94, 0.94, 0.94, 1, 1, 1, &ref_s);
      unsigned char *opt = pff_render(a, n, NULL, 0, 0.94, 0.94, 0.94, 0, 0, 1, &opt_s);
      int diff = max_pixel_diff(ref, opt, (size_t)fb_w * (size_t)fb_h * 4u);
      CHECK(diff == 0 && opt_s.panel_folds == 0 && opt_s.shut_checks > 0);
      free(ref);
      free(opt);
    }

    mb_render_trim();
    glDeleteFramebuffers(1, &nf);
    glDeleteTextures(1, &nt);
  }

  // 5j. Worst-case page (2400 glyphs + 1 rotated hairline + 16 cards): O(N) memoized shut checks, folds=0, diff=0.
  {
    mb_render_trim();
    cur_scale = 2.0;
    fb_w = 2560;
    fb_h = 1600;
    cur_w = 1280.0;
    cur_h = 800.0;
    GLuint nt = 0, nf = 0;
    glGenTextures(1, &nt);
    glBindTexture(GL_TEXTURE_2D, nt);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
    glGenFramebuffers(1, &nf);
    glBindFramebuffer(GL_FRAMEBUFFER, nf);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, nt, 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    target_fb = nf;
    ensure_prog_rect_impl(0);
    ensure_prog_flat_impl(0);
    const int cap = 2464;
    float *wa = (float *)malloc((size_t)cap * MB_INST * sizeof(float));
    CHECK(wa != NULL);
    if (wa) {
      int n = 0;
      rect_at(wa + n++ * MB_INST, 0, 0, cur_w, cur_h, 0, 0.94, 0.94, 0.94, 0, cur_w, cur_h);
      for (int i = 0; i < 2400; i++) {
        float *g = wa + n++ * MB_INST;
        rect_at(g, 4 + (i % 100) * 12, 2 + (i / 100) * 14, 9, 11, 1, 0.1, 0.1, 0.1, 0, cur_w, cur_h);
        g[12] = (float)(i % 300);
        g[14] = 18.0f;
        g[15] = 22.0f;
      }
      float *hr = wa + n++ * MB_INST;
      rect_at(hr, 0, 0, cur_w, 2, 0, 0.2, 0.2, 0.2, 0, cur_w, cur_h);
      hr[32] = 0.01f; hr[33] = 10.0f; hr[34] = 1.0f;
      for (int i = 0; i < 16; i++) {
        int c = i % 4, q0 = i / 4;
        double x = 4 + (c % 2) * (cur_w / 2), y = 4 + (c / 2) * (cur_h / 2);
        double w = cur_w / 2 - 8, h = cur_h / 2 - 8;
        if (q0) { x += 12; w -= 24; y += 8 + (q0 - 1) * (h - 16) / 3; h = (h - 16) / 3 - 6; }
        double shade = q0 ? 0.97 : 1.0;
        pff_round_rect(wa + n++ * MB_INST, x, y, w, h, 10, shade, shade, shade, cur_w, cur_h);
      }
      pff_stats ref_s, opt_s;
      unsigned char *ref = pff_render(wa, n, NULL, 0, 0.94, 0.94, 0.94, 1, 1, 1, &ref_s);
      unsigned char *opt = pff_render(wa, n, NULL, 0, 0.94, 0.94, 0.94, 0, 0, 1, &opt_s);
      int diff = max_pixel_diff(ref, opt, (size_t)fb_w * (size_t)fb_h * 4u);
      CHECK(diff == 0 && opt_s.panel_folds == 0 && opt_s.cand_scans > 0 && opt_s.shut_checks > 0 &&
            opt_s.shut_checks <= (uint32_t)n);
      free(ref);
      free(opt);
      free(wa);
    }
    mb_render_trim();
    glDeleteFramebuffers(1, &nf);
    glDeleteTextures(1, &nt);
  }

  // 5k. Cold start (>16 instances, no other plain square rect): first frame once ahead programs are ready folds cleanly.
  {
    mb_render_trim();
    cur_scale = 2.0;
    fb_w = 1384;
    fb_h = 1526;
    cur_w = 692.0;
    cur_h = 763.0;
    GLuint nt = 0, nf = 0;
    glGenTextures(1, &nt);
    glBindTexture(GL_TEXTURE_2D, nt);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
    glGenFramebuffers(1, &nf);
    glBindFramebuffer(GL_FRAMEBUFFER, nf);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, nt, 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    target_fb = nf;
    int n = 0;
    rect_at(a + n++ * MB_INST, 0, 0, cur_w, cur_h, 0, 0.96, 0.96, 0.96, 0, cur_w, cur_h);
    pff_round_rect(a + n++ * MB_INST, 64, 6, 564, 751, 16, 1.0, 1.0, 1.0, cur_w, cur_h);
    while (n < 24) {
      int row = n;
      pff_round_rect(a + row * MB_INST, 88, 20 + 24 * (row % 28), 420, 14, 5, 0.9, 0.9, 0.95, cur_w, cur_h);
      n++;
    }
    gl_set_prog_cache_dir(NULL);
    gl_setup();
    CHECK(prog_flat == 0 && prog_rect == 0);
    glass_forget();
    canvas_lost();
    gl_adaptive_reset();
    dirty_told = dirty_whole = dirty_n = 0;
    long pf0 = panel_floor_folds;
    gl_present(a, n, 0.96, 0.96, 0.96);
    CHECK(panel_floor_folds - pf0 == 0 && prog_rect == 0);
    unsigned char *cold0 = pixels_of_fb(nf);
    pthread_mutex_lock(&ahead_mu);
    uint32_t want = (prog_flat ? 0u : (1u << MB_SLOT_FLAT)) | (prog_rect ? 0u : (1u << MB_SLOT_RECT));
    ahead_claimed = slots_all() & ~want;
    ahead_busy_until_ns = 0;
    ahead_optional_until_ns = 0;
    unsigned agen = ahead_gen;
    pthread_mutex_unlock(&ahead_mu);
    int made = gl_progs_ahead(agen);
    CHECK(made >= 1 && prog_rect == 0);
    int sc0 = shader_compiles;
    pf0 = panel_floor_folds;
    dirty_told = dirty_whole = dirty_n = 0;
    gl_present(a, n, 0.96, 0.96, 0.96);
    CHECK(panel_floor_folds - pf0 == 1 && shader_compiles == sc0 && prog_rect != 0 && prog_flat != 0);
    unsigned char *cold1 = pixels_of_fb(nf);
    pff_stats ref_s;
    unsigned char *ref = pff_render(a, n, NULL, 0, 0.96, 0.96, 0.96, 1, 1, 1, &ref_s);
    CHECK(max_pixel_diff(ref, cold0, (size_t)fb_w * (size_t)fb_h * 4u) == 0);
    CHECK(max_pixel_diff(ref, cold1, (size_t)fb_w * (size_t)fb_h * 4u) == 0);
    free(cold0);
    free(cold1);
    free(ref);
    mb_render_trim();
    glDeleteFramebuffers(1, &nf);
    glDeleteTextures(1, &nt);
  }

  mb_render_trim();
  glDeleteFramebuffers(1, &fb);
  glDeleteTextures(1, &tex);
  fb_w = save_fb_w; fb_h = save_fb_h;
  cur_w = save_w; cur_h = save_h; cur_scale = save_sc;
  offscreen = save_off; over_other = save_over;
  target_fb = save_target;
  CHECK(glGetError() == GL_NO_ERROR);
  if (failed == f0) printf("gles_render: panel_floor_fold ok\n");
}

// Android passes the view dimensions as floats. Use a blue clear under the full white
// page in the reference to draw the prefix too. A short page never skips the prefix
// and needs the original white clear for the last row's partial coverage.
static void fractional_floor_test(void) {
  offscreen = 0;
  mb_render_trim();
  fb_w = 1080;
  fb_h = 2477;
  cur_scale = 3.077f;
  cur_w = fb_w / (float)cur_scale;
  cur_h = fb_h / (float)cur_scale;
  CHECK(cur_h > 805 && gl_view_height() == fb_h);
  GLuint tex, fb;
  glGenTextures(1, &tex);
  glBindTexture(GL_TEXTURE_2D, tex);
  glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
  glGenFramebuffers(1, &fb);
  glBindFramebuffer(GL_FRAMEBUFFER, fb);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
  CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
  target_fb = fb;
  float a[3 * MB_INST];
  for (int short_page = 0; short_page <= 1; short_page++) {
    double h = short_page ? 805 : cur_h;
    rect_at(a, 0, 0, cur_w, h, 0, 1, 1, 1, 0, cur_w, h);
    rect_at(a + MB_INST, 8, 8, 20, 20, 0, 1, 0, 0, 0, cur_w, h);
    rect_at(a + 2 * MB_INST, 0, 0, cur_w, h, 0, 0, 0, 0, 0, cur_w, h);
    mf_stats off, on;
    gl_surface_part_diag_reset();
    unsigned char *ref = mf_frame(a, 3, NULL, 0, NULL, 0, short_page, short_page, 1, 1, &off);
    CHECK(off.draws > 0 && !sp_diag.red_start && !sp_diag.main_floor_skipped);
    unsigned char *got = mf_frame(a, 3, NULL, 0, NULL, 0, 1, 1, 1, 0, &on);
    CHECK(surface_as_fresh(fb));  // a readback draws the list again but does not present it
    MBGlSurfacePartDiag d;
    gl_surface_part_diag_take(&d);
    int diff = max_pixel_diff(ref, got, (size_t)fb_w * fb_h * 4);
    printf("gles_render: fractional_floor h=%.9f red_start=%u main_floor_skipped=%u max_diff=%d\n",
           h, d.red_start, d.main_floor_skipped, diff);
    CHECK(diff == 0);
    CHECK(d.red_start == (short_page ? 0u : 1u));
    CHECK(d.main_floor_skipped == (short_page ? 0u : 2u));
    CHECK(short_page ? (ref[0] > 0 && on.draws > 0) : (ref[0] == 0 && !on.draws));
    free(ref);
    free(got);
  }
  mb_render_trim();
  glDeleteFramebuffers(1, &fb);
  glDeleteTextures(1, &tex);
  CHECK(glGetError() == GL_NO_ERROR);
}

// A list header containing row headers, with fixed glass above both ends.
// Compare a real ping-pong swap with a cold full render at the same offset: the canvas's own path (a desktop's,
// !gl_parts_whole; a tiler's scroll clip is drawn straight onto the surface, tiler_damage_test).
static void scroll_density_test(double scale, int keyboard) {
  GLuint saved_target = target_fb;
  int saved_offscreen = offscreen, saved_fb_w = fb_w, saved_fb_h = fb_h;
  double saved_w = cur_w, saved_h = cur_h, saved_scale = cur_scale;
  const int rows = 12;
  const double w = 351, h = keyboard ? 565 : 805;
  offscreen = 0;
  mb_render_trim();
  gl_parts_whole = 0;
  cur_w = w;
  cur_h = h;
  cur_scale = scale;
  fb_w = (int)round(w * scale);
  fb_h = (int)round(805 * scale);
  GLuint tex, fb;
  glGenTextures(1, &tex);
  glBindTexture(GL_TEXTURE_2D, tex);
  glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
  glGenFramebuffers(1, &fb);
  glBindFramebuffer(GL_FRAMEBUFFER, fb);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
  CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
  target_fb = fb;
  float headers[12 * MB_INST] = {0}, sc[16 * MB_INST] = {0};
  double mask[12] = {0};
  for (int i = 0; i < rows; i++) {
    float leaf[MB_INST], *a = headers + i * MB_INST;
    rect_at(leaf, 0, 4, 351, 63, 0, 0.2 + i * 0.05, 0.4, 0.8 - i * 0.04, 0, w, h);
    leaf[4] = 9;
    mb_host_group_set(9200 + i, leaf, mask, 1);
    a[1] = (float)(i * 72);
    a[5] = 13;
    a[12] = (float)(9200 + i);
    a[14] = 1;
  }
  mb_host_group_set(9212, headers, mask, rows);
  sc[5] = 13;
  sc[12] = 9212;
  sc[14] = (float)rows;
  sc[16] = (float)(0.5 / scale);
  sc[18] = (float)w;
  sc[19] = (float)h;
  for (int i = 0; i < 2; i++) {
    float *bar = sc + (rows + i) * MB_INST;
    rect_at(bar, 0, i ? h - 48 : 0, w, 48, 5, 1, 1, 1, -810 - i, w, h);
    bar[7] = 3;
    bar[11] = 0.25f;
  }
  sc[1] = (float)(-41 / scale);
  mb_host_render_dirty(0, 0, -1, -1);
  gl_present(sc, rows + 2, 0.94, 0.95, 0.97);
  unsigned char *ref = pixels_of_fb(fb), *start = NULL;
  CHECK(!canvas_ok);
  if (!keyboard) {
    sc[1] = (float)(-10 / scale);
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(sc, rows + 2, 0.94, 0.95, 0.97);
    start = pixels_of_fb(fb);
  }
  mb_render_trim();
  GLuint first = 0;
  for (int pass = 0; pass < 2; pass++) {
    sc[1] = (float)((pass ? -41 : -10) / scale);
    scroll_bands(sc[16], w, h, scale, pass ? -31 : -10);
    gl_present(sc, rows + 2, 0.94, 0.95, 0.97);
    CHECK(canvas_ok && canvas_fb && vy0 == fb_h - (int)round(h * scale));
    if (!pass) {
      first = canvas_fb;
      CHECK(!canvas_fb2);
    }
  }
  CHECK(canvas_fb != first && canvas_fb2 == first);
  scroll_compare("density", fb, ref, scale, keyboard);
  if (!keyboard) {
    // A reverse blit restores the earlier frame. Interrupt scrolling with
    // a different full frame (the canvas let go of), then resume: the canvas drawn whole once, then shifted again.
    for (int pass = 0; pass < 4; pass++) {
      GLuint prior = canvas_fb;
      int reverse = !(pass & 1);
      if (pass == 1) {
        sc[1] = (float)(-41 / scale);
        mb_host_render_dirty(0, 0, -1, -1);
        gl_present(sc, rows + 2, 0.94, 0.95, 0.97);
        CHECK(!canvas_ok);
        scroll_compare("interrupted", fb, ref, scale, keyboard);
        continue;
      }
      sc[1] = (float)((reverse ? -10 : -41) / scale);
      scroll_bands(sc[16], w, h, scale, reverse ? 31 : -31);
      gl_present(sc, rows + 2, 0.94, 0.95, 0.97);
      if (pass == 2) CHECK(canvas_ok && canvas_fb == prior);
      else CHECK(canvas_ok && canvas_fb != prior && canvas_fb2 == prior);
      scroll_compare(pass == 0 ? "reverse" : pass == 2 ? "resume" : "forward",
                     fb, reverse ? start : ref, scale, keyboard);
    }
    for (int i = 0; i < 5; i++) {
      sc[1] = (float)((i & 1 ? -41 : -10) / scale);
      mb_host_render_dirty(0, 0, -1, -1);
      gl_present(sc, rows + 2, 0.94, 0.95, 0.97);
      CHECK(!canvas_ok);
    }
    scroll_compare("static", fb, start, scale, keyboard);
    scroll_overlay_test(fb, sc, rows + 2, scale);
    scroll_mail_test(fb, scale);
    free(start);
  }
  free(ref);
  for (int i = 0; i <= rows; i++) mb_host_group_drop(9200 + i);
  mb_render_trim();
  target_fb = saved_target;
  offscreen = saved_offscreen;
  fb_w = saved_fb_w;
  fb_h = saved_fb_h;
  cur_w = saved_w;
  cur_h = saved_h;
  cur_scale = saved_scale;
  glBindFramebuffer(GL_FRAMEBUFFER, saved_target);
  current_draw_fb = saved_target;
  glDeleteFramebuffers(1, &fb);
  glDeleteTextures(1, &tex);
  CHECK(glGetError() == GL_NO_ERROR);
}

// A progressive header and a plain liquid capsule over fine strokes.
static int recovery_scene(float *scene, int frame, int W, int H) {
  int n = 0;
  for (int x = 30; x < 130; x += 5)
    rect_at(scene + n++ * MB_INST, x + frame, 247, 2, 14, 0, .08, .09, .1, 0, W, H);
  float *d = scene + n++ * MB_INST;
  rect_at(d, 0, 0, W, 76, 5, .96, .96, .94, -1, W, H);
  d[6] = 1; d[7] = 8.5; d[11] = .96; d[15] = 1; d[22] = -1; d[54] = 76; d[55] = 46;
  d = scene + n++ * MB_INST;
  liquid_at(d, 10, 226, 140, 56, 28, -2, W, H, 0);
  d[6] = 1; d[7] = .60; d[12] = .65; d[13] = 20; d[14] = 0; d[15] = 1; d[21] = 32;
  return n;
}

static void layer_scene(float *a, int W, int H) {
  rect_at(a, 10, 10, 40, 40, 14, 0, 0, 0, 0, W, H);
  a[7] = 6;
  rect_at(a + MB_INST, 20, 20, 10, 10, 0, 0, 1, 0, 0, W, H);
  rect_at(a + 2 * MB_INST, 10, 10, 40, 40, 15, 0, 0, 0, 0, W, H);
  rect_at(a + 3 * MB_INST, 60, 10, 40, 40, 8, 1, 1, 1, 0, W, H);
  a[3 * MB_INST + 7] = 6;
  a[3 * MB_INST + 12] = 1;
  rect_at(a + 4 * MB_INST, 70, 20, 10, 10, 0, 0, 0, 1, 0, W, H);
}

// Fail the first or an intermediate scratch level, the first slot, or the second (lookahead) slot.
// A failed frame must be redrawn whole even when the next damage only touches the bottom.
static void storage_recovery(unsigned char **ref, int W, int H, int scale) {
  const struct { int at, persist, oom; } cases[] = {
      {1, 0, 0}, {3, 0, 0}, {6, 0, 0}, {7, 0, 0}, {1, 1, 0}, {3, 1, 0}, {6, 1, 0}, {7, 1, 0}, {3, 1, 1}};
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    mb_render_trim();
    gl_adaptive_reset();
    storage_at = cases[i].at;
    storage_persistent = cases[i].persist;
    storage_oom = cases[i].oom;
    storage_n = storage_lost = incomplete = storage_leaks = 0;
    lost_tex = lost_fb = 0;
    for (int frame = -storage_persistent; frame < 2; frame++) {
      float scene[24 * MB_INST];
      int n = recovery_scene(scene, frame > 0, W, H);
      if (!storage_at) {
        cut[2] = cut[3] = 0;
        gl_dirty_add(30, 247, 100, 14);
      }
      gl_present(scene, n, .96, .96, .94);
      storage_at = 0;
      unsigned char *px = pixels_of_fb(target_fb);
      int top = px[4 * ((fb_h - 1 - 71 * scale) * fb_w + 12 * scale)];
      int valid = 0;
      for (int j = 0; j < MB_GLASS_SLOTS; j++) valid += !!slots[j].valid;
      int equal = frame >= 0 && !memcmp(px, ref[frame], (size_t)fb_w * fb_h * 4);
      GLenum err = glGetError();
      printf("gles storage: at=%d persistent=%d oom=%d frame=%d lost=%d incomplete=%d valid=%d top=%d err=%x equal=%d\n",
             cases[i].at, storage_persistent, storage_oom, frame, storage_lost, incomplete, valid, top, err, equal);
      CHECK(storage_lost == 1 + (storage_persistent && !storage_oom));
      CHECK(incomplete == storage_lost && !storage_leaks && !lost_tex && !lost_fb);
      CHECK(err == GL_NO_ERROR && !feedback_loops && top > 210);
      CHECK(!blur_chain && !lookahead_slot_mask && pictures_missing == (frame < 0));
      int flags = mb_render_take_gpu_error();
      CHECK(flags == (frame < 0 ? (storage_oom ? 1 : 2) : 0));
      CHECK(!mb_render_take_gpu_error());
      if (frame < 0) {
        CHECK(valid == (cases[i].at == 7));
        if (cases[i].at <= 5) {
          CHECK(!lv_w && !lv_h);
          for (int j = 0; j < 5; j++) CHECK(!lv[j].t && !lv[j].fb);
        }
      } else {
        CHECK(equal && valid == 2 + frame);
        if (frame) CHECK(cut[2] > 0 && cut[3] > 0 && cut[3] < fb_h);
      }
      free(px);
    }
  }

  // The layer target, its scratch pyramid and the lens all use the same allocator.
  float a[5 * MB_INST];
  layer_scene(a, W, H);
  mb_render_trim();
  gl_present(a, 5, 1, 1, 1);
  unsigned char *full = pixels_of_fb(target_fb);
  for (int at = 1; at <= 9; at += 4) {
    mb_render_trim();
    int lens_before = lens_levels_rebuilt;
    storage_at = at;
    storage_persistent = 1;
    storage_oom = storage_n = storage_lost = incomplete = storage_leaks = 0;
    gl_present(a, 5, 1, 1, 1);
    storage_at = 0;
    CHECK(storage_lost == 2 && incomplete == 2 && !storage_leaks && !lost_tex && !lost_fb);
    CHECK(pictures_missing && !mb_render_take_gpu_error() && glGetError() == GL_NO_ERROR && !feedback_loops);
    if (at == 1) CHECK(!bl_lv[0].t);
    if (at == 5) CHECK(!bl_py_w && !bl_py_h && !bl_py[0].t);
    CHECK(lens_levels_rebuilt == lens_before + (at == 9));
    if (at == 9) CHECK(!lens_w && !lens_h && !lens_lv[0].t);
    gl_dirty_add(70, 20, 1, 1);
    gl_present(a, 5, 1, 1, 1);
    unsigned char *px = pixels_of_fb(target_fb);
    CHECK(!memcmp(px, full, (size_t)fb_w * fb_h * 4) && !pictures_missing && glGetError() == GL_NO_ERROR);
    free(px);
  }
  free(full);
}

// The host arms a fixed deadline on the first error, then tests it on the drawing thread.
// Even a stationary frame with one tiny dirty rect must discard the raw capture and rebuild.
static void retry_glass(unsigned char *ref, int W, int H) {
  int64_t now = 1000000000LL, until = gl_solid_step(0, now, 2);
  CHECK(until == now + 15000000000LL);
  CHECK(gl_solid_step(until, until - 1, 2) == until);
  CHECK(gl_solid_step(until, until - 1, 0) == until);
  CHECK(prog_failed[MB_SLOT_POST] || prog_failed[MB_PROG_LIQUID_SINGLE]);
  CHECK(gl_solid_step(until, until, 0) == 0);
  CHECK(!prog_failed[MB_SLOT_POST] && !prog_failed[MB_PROG_LIQUID_PLAIN] && !prog_failed[MB_PROG_LIQUID_SINGLE]);
  CHECK(!canvas_ok && pictures_missing);
  for (int i = 0; i < MB_GLASS_SLOTS; i++) CHECK(!slots[i].valid);
  CHECK(gl_solid_step(0, until, 2) == until + 15000000000LL);
  fault = NO_FAULT;
  float scene[24 * MB_INST];
  int n = recovery_scene(scene, 0, W, H);
  gl_dirty_add(30, 247, 1, 1);
  gl_present(scene, n, .96, .96, .94);
  unsigned char *px = pixels_of_fb(target_fb);
  CHECK(post && progs[MB_PROG_LIQUID_PLAIN].p && !pictures_missing);
  CHECK(!memcmp(ref, px, (size_t)fb_w * fb_h * 4) && !mb_render_take_gpu_error() && glGetError() == GL_NO_ERROR);
  free(px);
}

// Each case gets a new, unshared context.
// The second frame changes just the strokes under the capsule; compare both to independent cold full frames.
static void program_recovery(EGLDisplay dpy, EGLConfig cfg, const EGLint *attrs) {
  const int W = 160, H = 300, scale = 3;
  const size_t bytes = W * H * scale * scale * 4;
  unsigned char *ref[2][2] = {{NULL}};
  const struct { int fault, persistent, cold; } cases[] = {
      {NO_FAULT, 0, 1}, {POST_LINK, 0, 0}, {PLAIN_LINK, 0, 0}, {GLASS_VS, 0, 0},
      {LIQUID_LINK, 1, 0}, {PLAIN_LINK, 1, 0}, {POST_LINK, 1, 1}, {POST_LINK, 1, 0}, {NO_FAULT, 0, 0}};
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, attrs);
    if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
      CHECK(0);
      break;
    }
    // (framebuffer names start again in each context: none is discarded in a new one)
    sim_discarded_n = 0;
    fault = cases[i].fault;
    persistent = cases[i].persistent;
    int cold = cases[i].cold, raw = persistent && fault == POST_LINK;
    injected = bad_uses = 0;
    bad_shader = bad_program = 0;
    surface_run.pending = surface_run.shown = 3;
    gl_setup();
    CHECK(!surface_run.pending && !surface_run.shown);
    CHECK(gl_offscreen(W, H, scale));
    gl_set_fixed_dt(1.0 / 120.0);
    int compiles = 0;
    for (int frame = 0; frame < 2; frame++) {
      float scene[24 * MB_INST];
      int n = recovery_scene(scene, frame, W, H);
      if (cold) {
        glass_forget();
        gl_adaptive_reset();
      } else if (frame) {
        cut[2] = cut[3] = 0;
        gl_dirty_add(30, 247, 100, 14);
      }
      gl_present(scene, n, .96, .96, .94);
      unsigned char *px = pixels_of_fb(target_fb);
      if (fault == LIQUID_LINK) {
        CHECK(injected == 4 && !bad_uses && !bad_program && !progs[MB_PROG_LIQUID_PLAIN].p &&
              !progs[MB_PROG_LIQUID_SINGLE].p);
        CHECK(mb_render_take_gpu_error() == 2 && !mb_render_take_gpu_error());
        CHECK(glGetError() == GL_NO_ERROR && !feedback_loops);
        free(px);
        retry_glass(ref[0][0], W, H);
        break;
      }
      if (!cold && frame) CHECK(cut[2] > 0 && cut[3] > 0 && cut[3] < fb_h);
      int diff = -1;
      if (cold) ref[raw][frame] = px;
      else {
        diff = 0;
        for (size_t j = 0; j < bytes; j += 4) diff += memcmp(ref[raw][frame] + j, px + j, 4) != 0;
        CHECK(diff == 0);
      }
      // Bright paper at the top, no sharp black strokes visible through the blurred capsule below.
      int top = px[4 * ((fb_h - 1 - 71 * scale) * fb_w + 12 * scale)];
      int low = 255;
      for (int x = 40 * scale; x < 120 * scale; x++) {
        int v = px[4 * ((fb_h - 1 - 254 * scale) * fb_w + x)];
        if (v < low) low = v;
      }
      printf("gles recovery: fault=%d persistent=%d frame=%d injected=%d bad_uses=%d top=%d low=%d diff=%d\n",
             fault, persistent, frame, injected, bad_uses, top, low, diff);
      CHECK(top > 210);
      CHECK(low > 60);
      CHECK(injected == (persistent ? 2 : fault != NO_FAULT));
      CHECK(!bad_uses && !bad_shader && !bad_program);
      CHECK((post != 0) == !raw);
      CHECK(mb_render_take_gpu_error() == (raw ? 2 : 0));
      CHECK(!mb_render_take_gpu_error());
      if (persistent && fault == PLAIN_LINK) CHECK(!progs[MB_PROG_LIQUID_PLAIN].p && progs[MB_PROG_LIQUID_SINGLE].p);
      CHECK(glGetError() == GL_NO_ERROR && !feedback_loops);
      if (frame) CHECK(glass_compiles == compiles);
      compiles = glass_compiles;
      if (!cold) free(px);
    }
    if (!cold && cases[i].fault == NO_FAULT) storage_recovery(ref[0], W, H, scale);
    if (raw) {
      // Post is still unavailable. Both a layer and a lens must composite their original children.
      float a[5 * MB_INST];
      layer_scene(a, W, H);
      gl_present(a, 5, 1, 1, 1);
      unsigned char *px = pixels_of_fb(target_fb);
      unsigned char *row = px + 4 * (fb_h - 1 - 25 * scale) * fb_w;
      CHECK(!memcmp(row + 4 * 25 * scale, (unsigned char[]){0, 255, 0, 255}, 4));
      CHECK(!memcmp(row + 4 * 75 * scale, (unsigned char[]){0, 0, 255, 255}, 4));
      CHECK(injected == 2 && glGetError() == GL_NO_ERROR && !feedback_loops);
      CHECK(!mb_render_take_gpu_error());  // a lens or blur layer alone does not request solid glass
      free(px);
      if (cold) {
        // Trim drops the fallback captures and permits a fresh attempt even with the same context.
        fault = NO_FAULT;
        mb_render_trim();
        gl_dirty_add(70, 20, 1, 1);
        gl_present(a, 5, 1, 1, 1);
        CHECK(post && glGetError() == GL_NO_ERROR);
      } else {
        retry_glass(ref[0][0], W, H);
      }
    }
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(dpy, ctx);
    sim_discarded_n = 0;
  }
  for (int j = 0; j < 2; j++) {
    free(ref[j][0]);
    free(ref[j][1]);
  }
}

// Real rotating color attachments, simulated EGL_EXT_buffer_age and EGL_KHR_partial_update. Record each pass's ground
// (its actual scissor), independently of the renderer's choice of repair path, and the damage it tells the surface.
static int test_age, age_queries;
static int query_age(void) { age_queries++; return test_age; }
// (spy_set_damage, each frame: how often told, what of it was wrong, its parts, and the age queries before the frame)
static int dmg_calls, dmg_bad, dmg_n, dmg_q0;
static int dmg_rects[MB_PARTS][4];
static void spy_set_damage(const int (*rects)[4], int n) {
  dmg_calls++;
  // (the buffer's age asked first, nothing yet drawn, cleared or copied onto the surface this frame)
  if (age_queries <= dmg_q0 || age_target_ops != 0 || !rects || n <= 0 || n > MB_PARTS) {
    dmg_bad++;
    return;
  }
  for (int i = 0; i < n; i++) {
    const int *d = rects[i];
    if (d[0] < 0 || d[1] < 0 || d[2] <= 0 || d[3] <= 0 || d[0] + d[2] > fb_w || d[1] + d[3] > fb_h) dmg_bad++;
    memcpy(dmg_rects[i], d, sizeof dmg_rects[i]);
  }
  dmg_n = n;
}

// A window's frame on a tiler as Android's host draws it: gl_present's, the buffer's age asked (query_age, test_age)
// and the surface told of the damage (spy_set_damage, its counts put back first), then swapped.
static void tiler_present(const float *sc, int n, double r, double g, double b) {
  size_t need = gl_frame_floats(n);
  if (fcap < need) {
    fcap = need * 2;
    fbuf = (float *)realloc(fbuf, fcap * sizeof(float));
  }
  int32_t cnt = mb_groups_floats(fbuf, sc, n);
  flip_layer_uvs(fbuf, cnt);
  dmg_calls = dmg_bad = dmg_n = 0;
  dmg_q0 = age_queries;
  age_target_ops = 0;
  gl_present_surface(cnt, r, g, b, query_age, spy_set_damage);
  surface_swapped();
}

// age_sequence's own content on top of the scene, frame `i` of `mode` (default '.': one short stroke at `x`, `y`, a new
// color each frame; 'c' a caret typing along lines, leaving a glyph behind it; 's' a message streaming in, growing down;
// 'm' three small marks apart, changing in turn; 'o' two large squares a point apart, both moving a point right a frame,
// what the buffers lack overlapping from frame to frame): appended to `sc` from `n`, how many there are then; what it changed
// against frame i - 1 (or all of it, frame 0) said with fm_said, as an app does.
static int age_content(char mode, int i, double x, double y, double px, double py, float *sc, int n, double h) {
  const double W = 150.0;
  if (mode == 'c') {
    for (int j = 0; j <= i; j++) {
      double cx = 20 + 6 * (j % 16), cy = 90 + 16 * (j / 16);
      if (j < i) rect_at(sc + n++ * MB_INST, cx, cy + 2, 4, 8, 0, 0.1, 0.1, 0.12, 0, W, h);
      else rect_at(sc + n++ * MB_INST, cx, cy, 2, 12, 0, 0.1, 0.4, 1, 0, W, h);
      if (j >= i - 1) fm_said(cx - 1, cy - 2, 8, 16);
    }
    return n;
  }
  if (mode == 's') {
    double grow = 10 + 4 * i, was = i ? 10 + 4 * (i - 1) : 0;
    float *bub = sc + n++ * MB_INST;
    rect_at(bub, 12, 80, 120, grow, 0, 0.86, 0.9, 1, 0, W, h);
    bub[4] = 6.0;
    rect_at(sc + n++ * MB_INST, 18, 80 + grow - 7, 8 + 3 * (i % 5), 4, 0, 0.1, 0.1, 0.12, 0, W, h);
    if (i) fm_said(12, 80 + was - 10, 120, grow - was + 11);
    else fm_said(12, 80, 120, grow + 1);
    return n;
  }
  if (mode == 'm') {
    static const double at[3][2] = {{20, 90}, {100, 140}, {40, 190}};
    for (int k = 0; k < 3; k++) {
      int c = 0, now = 0;
      for (int j = 0; j <= i; j++) {
        now = j % 3 == k || (k == 2 && j % 2 == 0);
        c += now;
      }
      rect_at(sc + n++ * MB_INST, at[k][0], at[k][1], 10, 10, 0, 0.1 + 0.15 * (c % 6), 0.3, 0.7, 0, W, h);
      if (now || !i) fm_said(at[k][0] - 1, at[k][1] - 1, 12, 12);
    }
    return n;
  }
  if (mode == 'o') {
    for (int k = 0; k < 2; k++) {
      double ox = 10 + i % 8 + k, was = 10 + (i ? (i - 1) % 8 : 0) + k;
      rect_at(sc + n++ * MB_INST, ox, 70, 100, 100, 0, 0.2 + 0.1 * (i % 6), 0.5 - 0.2 * k, 0.6, 0, W, h);
      fm_said(ox, 70, 100, 100);
      if (i) fm_said(was, 70, 100, 100);
    }
    return n;
  }
  rect_at(sc + n++ * MB_INST, x + 2, y + 2, 2, 12, 0, (i % 5) * 0.2, 0.4, 1, 0, W, h);
  fm_said(x, y, 6, 28.75);
  // (where the stroke was, gone)
  if (i && (px != x || py != y)) fm_said(px, py, 6, 28.75);
  return n;
}

// (age_sequence's last enabled pass: each frame's surface_part miss for want of history ('R', MB_SP_AGE_RANGE counted
// in miss_by_reason) or not ('-'), and the misses counted by reason over it)
static char age_range_at[65];
static uint32_t age_seq_misses[11];
#define AGE_BUFFERS 9

static void age_sequence(const GLuint *fb, const char *order, const char *events, const char *expected, int glass,
                         char mode) {
  unsigned char *cold[64];
  int frames = (int)strlen(order);
  CHECK(frames <= 64 && strlen(expected) == strlen(order) && (!events || strlen(events) == strlen(order)));
  for (int i = 0; i < frames; i++) CHECK(order[i] >= '0' && order[i] < '0' + AGE_BUFFERS);
  memset(age_range_at, 0, sizeof age_range_at);
  memset(age_seq_misses, 0, sizeof age_seq_misses);
  // (the frame changing much of the view ('H', 'W', 'b', 'g'): what it covers drawn anew from it on, so a buffer left
  // unrepaired there shows)
  int big_at = -1;
  char big_op = 0;
  for (int i = 0; events && i < frames && big_at < 0; i++)
    if (strchr("HWbg", events[i])) big_at = i, big_op = events[i];
  for (int pass = 0; pass <= 2; pass++) {
    int last[AGE_BUFFERS], view_gen = 1;
    for (int k = 0; k < AGE_BUFFERS; k++) last[k] = -1;
    int hits = 0, draws = 0, programs = 0, blits = 0, binds = 0, captures = 0, canvas = 0, damages = 0;
    double area = 0.0, hit_area = 0.0;
    double px = 80, py = 257;
    char got_at[65] = {0};
    glass_forget();
    canvas_invalidate();
    pictures_missing = 0;
    fm_shown(0);
    age_queries = 0;
    for (int i = 0; i < frames; i++) {
      int slot = order[i] - '0';
      target_fb = fb[slot];
      char op = events ? events[i] : '.';
      char was_op = events && i ? events[i - 1] : '.';
      // ('?': the surface cannot say, or is not the run's)
      test_age = op == '?' ? -1 : last[slot] < 0 || op == '0' ? 0 : i - last[slot];
      last[slot] = i;
      double x = op == 'M' ? 90 : op == 'E' ? 0 : 80;
      double y = op == 'K' ? 252 : 257;
      double h = op == 'K' ? 270 : 300;
      double scale = op == 'S' ? 2.25 : 2;
      double r = op == 'B' || op == 'b' ? 0.1 : 0.97;
      over_other = op == 'O';
      gl_set_glass_light_angle(op == 'L' ? 0.5 : 0);
      float sc[160 * MB_INST];
      int n = glass ? plain_chain_scene(sc, 0, 0, 0) : 0;
      if (big_at >= 0 && i >= big_at) {
        if (big_op == 'H') rect_at(sc + n++ * MB_INST, 0, 160, 150, 105, 0, 0.85, 0.30, 0.20, 0, 150, h);
        // (short of the caret drawn at y 257 in mode '.', so the part round it still loads what the buffer holds)
        else rect_at(sc + n++ * MB_INST, 0, 150, 150, 100, 0, 0.20, 0.60, 0.30, 0, 150, h);
      }
      if (op == 'V' || op == 'P')
        rect_at(sc + n++ * MB_INST, 10, 10, 8, 8, op == 'V' ? 9 : 4, 1, 1, 1, op == 'V' ? MB_VIEW_TEX + 1 : 7, 150, h);
      if (op == 'N') {
        rect_at(sc + n++ * MB_INST, 10, 10, 10, 10, 14, 0, 0, 0, 0, 150, h);
        rect_at(sc + n++ * MB_INST, 10, 10, 10, 10, 15, 0, 0, 0, 0, 150, h);
      }
      if (!pass) {
        n = age_content(mode, i, x, y, px, py, sc, n, h);
        memset(&fm_said_now, 0, sizeof fm_said_now);
        px = x;
        py = y;
        glass_forget();
        cur_w = 150; cur_h = h; cur_scale = scale;
        gl_dirty_add(0, 0, -1, -1);
        gl_present(sc, n, r, 0.97, 0.98);
        cold[i] = pixels_of_fb(target_fb);
        continue;
      }

      handed_frame got;
      if (op == 'R' || op == 'D' || op == 'J') {
        fm_made_frame((double[]){0, 0, 0, 0}, 1, 150, 300, r, 0.97, 0.98);
        fm_made.scale = 2;
        CHECK(fm_publish());
        if (op == 'R') {
          CHECK(fm_take(&got));
          fm_keep(&got, 0); // unshown readback
        } else if (op == 'D') fm_drop_pending(); // J: overwritten
      }
      if (op == 'A') fm_shown(0); // reactivated
      if (op == 'C') gl_surface_told();
      if (op == 'T') mb_render_trim();
      if (op == 'G' || op == 'g') glass_forget();
      if (op == 'Y') view_gen++;
      if (op == 'U') __atomic_store_n(&veil_settling, 1, __ATOMIC_RELEASE); // previous frame still easing
      if (op == 'Q') gl_record_oom();
      if (op == 'F') fm_said_shift(0, 0, 150, h, 0, -2);
      if (op == '2') fm_said(1, 1, 2, 2);
      // (more than SURFACE_PART_MAX_AREA of the view, half of it: drawn whole; 'H', over a third of it, within it)
      // ('b', 'g': as much with the ground changed, or the glass's captures forgotten, too)
      if (op == 'W' || op == 'b' || op == 'g') fm_said(0, 150, 150, 150);
      if (op == 'H') fm_said(0, 160, 150, 105);
      // (the extra instance of a frame, and where it was the frame after)
      if (strchr("VPN", op) || (strchr("VPN", was_op) && i)) fm_said(10, 10, 10, 10);
      n = age_content(mode, i, x, y, px, py, sc, n, h);
      px = x;
      py = y;
      float *f = fm_present(gl_frame_floats(n), n, r, 0.97, 0.98, 150, h, scale);
      fm_made.count = mb_groups_floats_scan(f, sc, n, 1, &fm_made.scan_flags);
      CHECK(fm_publish());
      CHECK(fm_take(&got));
      fm_keep(&got, 1);

      chat_stats_begin(target_fb);
      current_draw_fb = (GLuint)-1;
      age_target = target_fb;
      age_ground = 0;
      age_target_ops = 0;
      age_grounds_n = 0;
      dmg_calls = dmg_bad = dmg_n = 0;
      dmg_q0 = age_queries;
      int before = blurs_made, q = age_queries;
      MBGlSurfacePartDiag d0, d1;
      gl_surface_part_diag_take(&d0);
      gl_present_window_damage(op == 'Z' ? 0 : view_gen, pass == 2 && op != '-' ? query_age : NULL,
                               pass == 2 ? spy_set_damage : NULL);
      gl_surface_part_diag_take(&d1);
      // (at most one outcome a frame, each miss counted under its reason alone, a hit under none)
      {
        uint32_t by = 0;
        for (int k = 0; k < 11; k++) {
          CHECK(d1.miss_by_reason[k] >= d0.miss_by_reason[k]);
          by += d1.miss_by_reason[k] - d0.miss_by_reason[k];
          if (pass == 2) age_seq_misses[k] += d1.miss_by_reason[k] - d0.miss_by_reason[k];
        }
        CHECK(d1.miss_by_reason[MB_SP_HIT] == 0);
        CHECK(by == d1.misses - d0.misses && by + (d1.hits - d0.hits) <= 1);
        if (by) CHECK(d1.miss_by_reason[d1.last_reason] == d0.miss_by_reason[d1.last_reason] + 1);
        if (pass == 2)
          age_range_at[i] = d1.miss_by_reason[MB_SP_AGE_RANGE] != d0.miss_by_reason[MB_SP_AGE_RANGE] ? 'R' : '-';
      }
      if (op == 'Q') {
        CHECK(mb_render_take_gpu_error() == 1);
        CHECK(!gl_solid_step(1, 2, 0)); // recovery invalidates the captures and requires a full draw
      }
      fm_shown(!encode_missing);
      if (op != 'X') surface_swapped(); // no swap confirmation: next draw must not reuse
      chat_stats st;
      chat_stats_end(&st, 1, before, 0);
      age_target = 0;
      int hit = age_ground > 0 && !st.ops[PC_TARGET][PO_CLEAR_FULL];
      int want = pass == 2 && expected[i] == '+';
      if (hit != want) fprintf(stderr, "age mode=%c frame=%d op=%c age=%d hit=%d expected=%d shown=%d\n",
                               mode, i, op, test_age, hit, want, surface_run.shown);
      CHECK(hit == want);
      // (the buffer's age asked at most once, the surface told of the damage only in a frame drawn in part, all of it
      // first, exactly the rectangles then drawn in, nothing discarded or copied onto it whole)
      CHECK(age_queries - q <= 1);
      CHECK(!dmg_bad);
      CHECK(dmg_calls == hit);
      // (nothing of a frame whose buffer's age could not be asked kept: the next drawn whole before any in part)
      if (op == '?' && pass == 2) CHECK(age_queries - q == 1 && !surface_run.shown && !surface_run.pending);
      if (hit && mode == 'o') CHECK(dmg_n == 1);
      if (hit) {
        CHECK(dmg_n > 0 && age_grounds_n == dmg_n);
        for (int k = 0; k < dmg_n && k < age_grounds_n; k++)
          CHECK(!memcmp(dmg_rects[k], age_grounds[k], sizeof dmg_rects[k]));
        CHECK(!st.fb_blits && !st.blurs && !canvas_ok && !st.invalidates && st.ops[PC_TARGET][PO_LOAD] >= 1);
        double part = 0.0;
        for (int k = 0; k < dmg_n; k++) part += (double)dmg_rects[k][2] * dmg_rects[k][3];
        // (of what shows: within 0.31 of it where little changed, within SURFACE_PART_MAX_AREA, and the pixel round each
        // part, from a frame changing much of it within that ('H') through the three after it, which repair it with theirs)
        int large = big_op == 'H' && i >= big_at && i <= big_at + 3;
        CHECK(part <= (large ? SURFACE_PART_MAX_AREA + 0.05 : 0.31) * fb_w * vhp);
        hit_area += part;
        area += part;
        damages += dmg_n;
      } else {
        area += (double)fb_w * fb_h;
      }
      if (canvas_ok || strchr("WSPVONZUQGbg", op)) CHECK(age_queries == q);
      // (a scroll on a tiler drawn whole straight onto the surface: no canvas, the run kept for the next frame)
      CHECK(!canvas_ok);
      if (op == 'F' && pass == 2) CHECK(surface_run.shown == 1);
      // (a frame whose ground changed, or whose glass could not be planned, begins the run again however much it
      // changed: what it changed against the frame before is not known)
      if (strchr("Bbg", op) && pass == 2) CHECK(surface_run.shown == 1);
      hits += hit;
      got_at[i] = hit ? '+' : '.';
      binds += st.fb_binds; blits += st.fb_blits; captures += st.blurs;
      draws += st.draws; programs += st.programs;
      for (int o = 0; o < PO_N; o++) canvas += st.ops[PC_CANVAS][o];
      unsigned char *pix = pixels_of_fb(target_fb);
      CHECK(memcmp(pix, cold[i], (size_t)fb_w * fb_h * 4) == 0);
      free(pix);
      if (pass == 2) free(cold[i]);
      CHECK(glGetError() == GL_NO_ERROR);
    }
    if (!pass) continue;
    printf("gles_render_test: simulated_age mode=%c order=%s events=%s enabled=%d at=%s hits=%d/%d queries=%d damages=%d "
           "target_px=%.0f/%d hit_px=%.0f canvas=%d blits=%d blurs=%d draws=%d programs=%d binds=%d age_range=%s\n",
           mode, order, events ? events : "caret", pass == 2, got_at, hits, frames, age_queries, damages, area,
           frames * fb_w * fb_h, hit_area, canvas, blits, captures, draws, programs, binds,
           pass == 2 ? age_range_at : "-");
  }
}

// Verify the three surface_part() gate fixes (offscreen invisible glass, slightly out-of-bounds dirty
// rects, and kind == 8 ContentLens) against cold whole-frame renders byte-for-byte, and confirm that
// kind == 14/15 BlurLayer still falls back to whole-frame with MB_SP_INST_KIND diagnostics.
static void surface_part_gate_fixes_test(const GLuint *fb) {
  const double W = 150.0, H = 300.0, scale = 2.0;
  for (int sc_case = 0; sc_case < 5; sc_case++) {
    // 0: offscreen invisible glass, 1: out-of-bounds dirty clamp, 2: ContentLens disjoint,
    // 3: ContentLens intersecting dirty rect, 4: BlurLayer (kind 14/15) fallback + diag
    int frames = sc_case == 4 ? 4 : 6;
    unsigned char *cold[6] = {0};
    for (int pass = 0; pass < 2; pass++) {
      int last[2] = {-1, -1};
      int view_gen = 10 + sc_case;
      glass_forget();
      canvas_invalidate();
      surface_forget();
      pictures_missing = 0;
      fm_shown(0);
      age_queries = 0;
      for (int i = 0; i < frames; i++) {
        int slot = i & 1;
        target_fb = fb[slot];
        test_age = last[slot] < 0 ? 0 : i - last[slot];
        last[slot] = i;
        float sc[160 * MB_INST];
        int n = 0;
        if (sc_case == 0) {
          n = plain_chain_scene(sc, 0, 0, 0);
          // Offscreen invisible glass (x1 < 0 -> grab_of_with_donors returns 0).
          liquid_at(sc + n++ * MB_INST, -120, 40, 60, 30, 12, -31, W, H, 0);
          rect_at(sc + n++ * MB_INST, 80, 200, 10, 10, 0, (i % 5) * 0.2, 0.4, 0.8, 0, W, H);
          if (pass) fm_said(78, 198, 14, 14);
        } else if (sc_case == 1) {
          n = plain_chain_scene(sc, 0, 0, 0);
          double r0 = (i % 2 == 0) ? 0.1 + 0.15 * (i % 5) : 0.2;
          double r1 = (i % 2 == 1) ? 0.1 + 0.15 * (i % 5) : 0.7;
          rect_at(sc + n++ * MB_INST, 0, 180, 10, 10, 0, r0, 0.35, 0.75, 0, W, H);
          rect_at(sc + n++ * MB_INST, 120, 290, 10, 10, 0, r1, 0.55, 0.25, 0, W, H);
          if (pass) {
            if (i % 2 == 0) fm_said(-2.0, 178.0, 14.0, 14.0);
            else fm_said(118.0, 288.0, 14.0, 15.0);  // y + h = 303.0 = cur_h + 3.0
          }
        } else if (sc_case == 2) {
          // plain_chain_scene variant 4 includes a kind == 8 ContentLens at (40, 50, 24, 16).
          n = plain_chain_scene(sc, 0, 0, 4);
          rect_at(sc + n++ * MB_INST, 80, 200, 10, 10, 0, (i % 5) * 0.2, 0.4, 0.8, 0, W, H);
          if (pass) fm_said(78, 198, 14, 14);
        } else if (sc_case == 3) {
          rect_at(sc + n++ * MB_INST, 0, 0, W, H, 0, 0.94, 0.95, 0.97, 0, W, H);
          float *ln = sc + n++ * MB_INST;
          rect_at(ln, 40, 120, 32, 20, 8, 1, 1, 1, 0, W, H);
          ln[4] = 8.0f;
          ln[7] = 2.0f;
          ln[11] = 1.0f;
          ln[12] = 1.0f;
          rect_at(sc + n++ * MB_INST, 46, 124, 20, 12, 0, 0.15 + 0.18 * (i % 5), 0.45, 0.85, 0, W, H);
          if (pass) fm_said(34, 114, 44, 32);
        } else {
          rect_at(sc + n++ * MB_INST, 0, 0, W, H, 0, 0.94, 0.95, 0.97, 0, W, H);
          float *bl = sc + n++ * MB_INST;
          rect_at(bl, 20, 40, 24, 16, 14, 0, 0, 0, 0, W, H);
          bl[7] = 2.0f;
          rect_at(sc + n++ * MB_INST, 22, 42, 20, 12, 0, 0.8, 0.3, 0.2, 0, W, H);
          rect_at(sc + n++ * MB_INST, 20, 40, 24, 16, 15, 0, 0, 0, 0, W, H);
          rect_at(sc + n++ * MB_INST, 80, 200, 10, 10, 0, (i % 5) * 0.2, 0.4, 0.8, 0, W, H);
          if (pass) fm_said(78, 198, 14, 14);
        }
        if (!pass) {
          glass_forget();
          cur_w = W; cur_h = H; cur_scale = scale;
          gl_dirty_add(0, 0, -1, -1);
          gl_present(sc, n, 0.97, 0.97, 0.98);
          cold[i] = pixels_of_fb(target_fb);
          continue;
        }
        handed_frame got;
        float *f = fm_present(gl_frame_floats(n), n, 0.97, 0.97, 0.98, W, H, scale);
        fm_made.count = mb_groups_floats_scan(f, sc, n, 1, &fm_made.scan_flags);
        CHECK(fm_publish());
        CHECK(fm_take(&got));
        fm_keep(&got, 1);

        chat_stats_begin(target_fb);
        current_draw_fb = (GLuint)-1;
        age_target = target_fb;
        age_ground = 0;
        age_target_ops = 0;
        age_grounds_n = 0;
        dmg_calls = dmg_bad = dmg_n = 0;
        dmg_q0 = age_queries;
        int before = blurs_made;
        // (this frame's outcome alone: last_* keep the last miss once there is one)
        gl_surface_part_diag_reset();
        gl_present_window_damage(view_gen, query_age, spy_set_damage);
        fm_shown(!encode_missing);
        surface_swapped();
        chat_stats st;
        chat_stats_end(&st, 1, before, 0);
        age_target = 0;

        MBGlSurfacePartDiag diag;
        gl_surface_part_diag_take(&diag);
        int hit = age_ground > 0 && !st.ops[PC_TARGET][PO_CLEAR_FULL];
        if (sc_case < 4) {
          int want = i >= 2;
          if (hit != want)
            fprintf(stderr, "surface_part_gate_fixes case=%d frame=%d hit=%d want=%d reason=%d sub=0x%x\n",
                    sc_case, i, hit, want, diag.last_reason, diag.last_sub);
          CHECK(hit == want);
          CHECK(dmg_calls == want && !dmg_bad);
          if (want) CHECK(diag.last_reason == MB_SP_HIT && dmg_n >= 1);
        } else {
          CHECK(hit == 0 && dmg_calls == 0);
          if (i >= 2) CHECK(diag.last_reason == MB_SP_INST_KIND && (diag.last_sub & 0xffu) == 14u);
        }
        unsigned char *pix = pixels_of_fb(target_fb);
        CHECK(memcmp(pix, cold[i], (size_t)fb_w * fb_h * 4) == 0);
        free(pix);
        CHECK(glGetError() == GL_NO_ERROR);
      }
    }
    for (int i = 0; i < frames; i++) free(cold[i]);
  }
  printf("gles_render_test: surface_part_gate_fixes ok\n");
}

// A frame showing an offscreen layer is drawn in part while that layer is unchanged, its pixels those of the whole
// frame, on surfaces of 1, 2 and 3 buffers (each buffer's age that many). `scene`: 0 the layer alone, 1 under liquid
// glass, 2 under a progressive blur. A change of the layer is made at frame LAYER_AT:
enum {
  LT_STILL,    // none
  LT_MOVED,    // the quad alone moves, a point a frame, both its places told
  LT_FADED,    // the quad alone changes opacity each frame, told
  LT_APPEARS,  // the quad shown from then on, told
  LT_LEAVES,   // the quad shown until then, told
  LT_DRAWN,    // drawn again, as large
  LT_RESIZED,  // drawn again, of another size
  LT_REMADE,   // destroyed, then made again before the frame
  LT_GONE,     // destroyed, made again three frames later
  LT_CONTEXT,  // every layer and the canvas lost with the GL context, then made again before the frame
  LT_KEPT_RUN, // drawn again and told, the run kept as if nothing had forgotten it: what was told must cover it
  LT_UNTOLD,   // the same and not told: stale pixels, which this test must see
  LT_COUNT
};
#define LAYER_AT 5
#define LAYER_FRAMES 12
#define LAYER_ID 4242

static void layer_test_draw(int look, int large) {
  const double w = large ? 60 : 40, h = large ? 45 : 30;
  float q[2 * MB_INST];
  rect_at(q, 0, 0, w, h, 0, look ? 0.1 : 0.9, 0.5, look ? 0.9 : 0.2, 0, w, h);
  rect_at(q + MB_INST, 4, 4, w / 2, h / 3, 0, 1.0, look ? 0.9 : 0.1, 0.3, 0, w, h);
  CHECK(gl_layer_render(LAYER_ID, large ? 120 : 80, large ? 90 : 60, 2.0, q, 2) == 1);
}

static int layer_write_render(void) {
  layer_test_draw(1, 0);
  return 1;
}
static int layer_write_shader(void) { return gl_shader_run(LAYER_ID, LAYER_ID, 80, 60, NULL, 0, NULL, 0, 0); }
static int layer_test_mesh(int w, int h) {
  const float verts[] = {0, 0, 0, 0, 40, 0, 1, 0, 40, 40, 1, 1, 0, 40, 0, 1};
  const int32_t idx[] = {0, 1, 2, 0, 2, 3};
  float cmd[24] = {0, 6, 0, 0, 0, 0, 0, 1, 16, 16, 1.0f / 16, 1.0f / 16};
  cmd[21] = 1;
  return gl_mesh_draw_batch(LAYER_ID, w, h, 1, verts, 4, idx, 6, cmd, 1);
}
static int layer_write_mesh(void) { return layer_test_mesh(80, 60); }
static int layer_write_upload(void) {
  static uint8_t px[80 * 60 * 4];
  memset(px, 0x7f, sizeof px);
  return gl_layer_upload_rgba(LAYER_ID, 80, 60, px, sizeof px);
}
static int layer_write_destroy(void) {
  gl_layer_destroy(LAYER_ID);
  return 0;
}
// (another size: the old texture gone before the new one's framebuffer is refused)
static int layer_write_render_refused(void) {
  float q[MB_INST];
  rect_at(q, 0, 0, 20, 20, 0, 1, 1, 1, 0, 20, 20);
  fail_fb_status = 1;
  return gl_layer_render(LAYER_ID, 40, 40, 2.0, q, 1);
}
static int layer_write_shader_refused(void) {
  fail_fb_status = 1;
  return gl_shader_run(LAYER_ID, LAYER_ID, 40, 40, NULL, 0, NULL, 0, 0);
}
static int layer_write_mesh_refused(void) {
  fail_fb_status = 1;
  return layer_test_mesh(40, 40);
}
static int layer_write_upload_refused(void) {
  fail_sub_image = 1;
  int seen = gl_oom_seen, wrote = layer_write_upload();
  gl_oom_seen = seen;
  return wrote;
}

// `write` changes layer LAYER_ID between two frames of a run drawn in part. Where it says so (`ok`), the next frame is
// whole, counted as one for a layer written, and the one after in part again; where it fails, nothing drawn of the
// layer is kept (the run, and a canvas, which a host asking no buffer age draws into).
static void layer_write_test(const char *what, int (*write)(void), int ok) {
  int saved_whole = gl_parts_whole, saved_age = test_age, f0 = failed;
  uint32_t saved_scan = active_scan_flags;
  const double w = cur_w, h = cur_h;
  if (!mb_layer_gl_tex(LAYER_ID)) layer_test_draw(0, 0);
  gl_parts_whole = 1;
  active_scan_flags = ~0u;
  glass_forget();
  canvas_invalidate();
  pictures_missing = 0;
  for (int i = 0; i < 5; i++) {
    if (i == 3) {
      if (!ok) {
        CHECK(surface_run.shown == 3);
        canvas_ok = 1;
        CHECK(!write());
        CHECK(!canvas_ok && !surface_run.shown && !surface_run.pending);
        CHECK(!fail_fb_status && !fail_sub_image);
        break;
      }
      CHECK(write());
    }
    float sc[3 * MB_INST];
    rect_at(sc, 0, 0, w, h, 0, 1, 1, 1, 0, w, h);
    rect_at(sc + MB_INST, 0, 0, w / 2, h / 2, 4, 1, 1, 1, MB_LAYER_TEX + LAYER_ID, w, h);
    rect_at(sc + 2 * MB_INST, 0, h - 4, 4, 4, 0, i * 0.2, 0, 0, 0, w, h);
    test_age = i ? 1 : 0;
    gl_surface_part_diag_reset();
    if (i) gl_dirty_add(0, h - 4, 4, 4);
    else gl_dirty_add(0, 0, -1, -1);
    tiler_present(sc, 3, 1, 1, 1);
    MBGlSurfacePartDiag d;
    gl_surface_part_diag_take(&d);
    int hit = i && i != 3;
    CHECK(d.hits == (uint32_t)hit && d.hits_with_layer == (uint32_t)hit && dmg_calls == hit);
    CHECK(d.miss_layer_written == (uint32_t)(i == 3));
  }
  if (failed && !f0) fprintf(stderr, "surface_part_layers: %s\n", what);
  canvas_invalidate();
  gl_parts_whole = saved_whole;
  active_scan_flags = saved_scan;
  test_age = saved_age;
}

// miss_layer_written counts the frames after a write refused at the run or at vhp alone, whatever else would have had
// them drawn whole; one more precondition failed, and the frame is not counted. Each is one miss, of one reason.
static void layer_miss_mixed_test(void) {
  const int saved_whole = gl_parts_whole, saved_age = test_age;
  const uint32_t saved_scan = active_scan_flags;
  const double w = cur_w, h = cur_h;
  const struct {
    int (*write)(void);
    double part, ground; // of the window told, the ground's blue
    int missing, reason, counted;
  } cases[] = {
      {layer_write_render, 0.6, 1, 0, MB_SP_PRECOND, 1},
      {layer_write_upload, 0.6, 1, 0, MB_SP_CUR_AREA, 0},
      {layer_write_upload, 0.05, 0.5, 0, MB_SP_RUN_KEY, 1},
      {NULL, 0.05, 0.5, 0, MB_SP_RUN_KEY, 0},
      {layer_write_render, 0.05, 1, 1, MB_SP_PRECOND, 0},
  };
  gl_parts_whole = 1;
  active_scan_flags = ~0u;
  for (int c = 0; c < (int)(sizeof cases / sizeof *cases); c++) {
    if (!mb_layer_gl_tex(LAYER_ID)) layer_test_draw(0, 0);
    glass_forget();
    canvas_invalidate();
    pictures_missing = 0;
    for (int i = 0; i < 3; i++) {
      float sc[2 * MB_INST];
      rect_at(sc, 0, 0, w, h, 0, 1, 1, 1, 0, w, h);
      rect_at(sc + MB_INST, 0, 0, w / 2, h / 2, 4, 1, 1, 1, MB_LAYER_TEX + LAYER_ID, w, h);
      if (i == 2 && cases[c].write) CHECK(cases[c].write());
      if (i == 2) pictures_missing = cases[c].missing;
      test_age = i ? 1 : 0;
      gl_surface_part_diag_reset();
      if (i) gl_dirty_add(0, 0, w, h * (i == 2 ? cases[c].part : 0.05));
      else gl_dirty_add(0, 0, -1, -1);
      tiler_present(sc, 2, 1, 1, i == 2 ? cases[c].ground : 1);
      MBGlSurfacePartDiag d;
      gl_surface_part_diag_take(&d);
      if (i == 1) CHECK(d.hits == 1);
      if (i < 2) continue;
      CHECK(!d.hits && d.misses == 1 && d.last_reason == cases[c].reason);
      CHECK(d.miss_by_reason[cases[c].reason] == 1);
      CHECK(d.miss_layer_written == (uint32_t)cases[c].counted);
    }
  }
  pictures_missing = 0;
  canvas_invalidate();
  gl_parts_whole = saved_whole;
  active_scan_flags = saved_scan;
  test_age = saved_age;
}

static void surface_part_layers_test(const GLuint *fb) {
  const double W = 150.0, H = 300.0, scale = 2.0, LX = 20, LY = 12, LW = 40, LH = 30;
  int saved_age = test_age, stale_seen = 0;
  for (int buffers = 1; buffers <= 3; buffers++)
  for (int scene = 0; scene < 3; scene++)
  for (int change = 0; change < LT_COUNT; change++)
  for (int inside = 0; inside < 2; inside++) {
    unsigned char *cold[LAYER_FRAMES] = {0};
    int differ = 0;
    for (int pass = 0; pass < 2; pass++) {
      glass_forget();
      canvas_invalidate();
      surface_forget();
      pictures_missing = 0;
      fm_shown(0);
      age_queries = 0;
      layer_test_draw(0, 0);
      int since = 0; // the first frame of the run
      for (int i = 0; i < LAYER_FRAMES; i++) {
        int changed = i == LAYER_AT && change >= LT_DRAWN, gone = 0;
        // (made before frame 0)
        int written = !i || (changed && change < LT_KEPT_RUN);
        int shown = change == LT_APPEARS ? i >= LAYER_AT : change == LT_LEAVES ? i < LAYER_AT : 1;
        if (changed) {
          __typeof__(surface_run) run = surface_run;
          const int run_vhp = vhp, run_vy0 = vy0;
          if (change == LT_REMADE || change == LT_GONE) gl_layer_destroy(LAYER_ID);
          if (change == LT_CONTEXT) {
            gl_layers_lost();
            canvas_lost();
            surface_forget();
          }
          if (change != LT_GONE) layer_test_draw(1, change == LT_RESIZED);
          if (change >= LT_KEPT_RUN) surface_run = run, vhp = run_vhp, vy0 = run_vy0;
          else since = i;
        }
        if (change == LT_GONE && i >= LAYER_AT) {
          gone = i < LAYER_AT + 3;
          if (i == LAYER_AT + 3) {
            layer_test_draw(1, 0);
            changed = written = 1;
            since = i;
          }
        }
        target_fb = fb[i % buffers];
        test_age = i < buffers ? 0 : buffers;
        float sc[16 * MB_INST];
        int n = 0;
        double lx = LX + (change == LT_MOVED ? i : 0);
        rect_at(sc + n++ * MB_INST, 0, 0, W, H, 0, 0.94, 0.95, 0.97, 0, W, H);
        rect_at(sc + n++ * MB_INST, 10, 30, 60, 6, 0, 0.1, 0.2, 0.3, 0, W, H);
        if (shown) {
          rect_at(sc + n * MB_INST, lx, LY, LW, LH, 4, 1, 1, 1, (double)(MB_LAYER_TEX + LAYER_ID), W, H);
          if (change == LT_FADED) sc[n * MB_INST + 11] = 1.0f - 0.07f * (float)i;
          n++;
        }
        // this frame's own change, over the layer or far from it
        double dx = inside ? 34 : 90, dy = inside ? 22 : 220;
        rect_at(sc + n++ * MB_INST, dx, dy, 10, 8, 0, (i % 5) * 0.2, 0.4, 0.8, 0, W, H);
        if (scene == 1) liquid_at(sc + n++ * MB_INST, 28, 18, 52, 30, 15, -21, W, H, 0);
        if (scene == 2) chain_progressive_at(sc + n++ * MB_INST, 0, 50, 1, -20, 0);
        if (!pass) {
          glass_forget();
          cur_w = W; cur_h = H; cur_scale = scale;
          gl_dirty_add(0, 0, -1, -1);
          gl_present(sc, n, 0.97, 0.97, 0.98);
          cold[i] = pixels_of_fb(target_fb);
          continue;
        }
        fm_said(dx - 2, dy - 2, 14, 12);
        if ((changed && change != LT_UNTOLD) || change == LT_FADED ||
            (i == LAYER_AT && (change == LT_APPEARS || change == LT_LEAVES))) fm_said(lx, LY, LW, LH);
        if (change == LT_MOVED && i) fm_said(lx - 1, LY, LW + 1, LH);
        handed_frame got;
        float *f = fm_present(gl_frame_floats(n), n, 0.97, 0.97, 0.98, W, H, scale);
        fm_made.count = mb_groups_floats_scan(f, sc, n, 1, &fm_made.scan_flags);
        CHECK(fm_publish());
        CHECK(fm_take(&got));
        fm_keep(&got, 1);

        chat_stats_begin(target_fb);
        current_draw_fb = (GLuint)-1;
        age_target = target_fb;
        age_ground = 0;
        age_target_ops = 0;
        age_grounds_n = 0;
        dmg_calls = dmg_bad = dmg_n = 0;
        dmg_q0 = age_queries;
        int before = blurs_made;
        gl_surface_part_diag_reset();
        gl_present_window_damage(40, query_age, spy_set_damage);
        fm_shown(!encode_missing);
        surface_swapped();
        chat_stats st;
        chat_stats_end(&st, 1, before, 0);
        age_target = 0;

        MBGlSurfacePartDiag diag;
        gl_surface_part_diag_take(&diag);
        int hit = age_ground > 0 && !st.ops[PC_TARGET][PO_CLEAR_FULL];
        int want = !gone && i - since >= buffers;
        unsigned char *pix = pixels_of_fb(target_fb);
        int same = memcmp(pix, cold[i], (size_t)fb_w * fb_h * 4) == 0;
        free(pix);
        if (hit != want || (!same && change != LT_UNTOLD))
          fprintf(stderr, "surface_part_layers buffers=%d scene=%d change=%d inside=%d frame=%d hit=%d want=%d same=%d "
                  "reason=%d sub=0x%x\n", buffers, scene, change, inside, i, hit, want, same, diag.last_reason,
                  diag.last_sub);
        CHECK(hit == want);
        CHECK(dmg_calls == want && !dmg_bad);
        if (want) CHECK(diag.last_reason == MB_SP_HIT && dmg_n >= 1);
        // (what the frame counts: for a layer written this frame alone, or showing one)
        CHECK(diag.miss_layer_written == (uint32_t)(written && !gone));
        CHECK(diag.miss_layer_written <= diag.misses);
        CHECK(diag.hits_with_layer == (uint32_t)(hit && shown));
        if (change == LT_UNTOLD) differ += !same;
        else CHECK(same);
        CHECK(glGetError() == GL_NO_ERROR);
      }
    }
    if (change == LT_UNTOLD) {
      // (this frame's own change under the glass or the blur has all of it drawn again, the layer beneath with it)
      if (!scene || !inside) CHECK(differ > 0);
      stale_seen += differ;
    }
    for (int i = 0; i < LAYER_FRAMES; i++) free(cold[i]);
  }
  gl_layer_destroy(LAYER_ID);

  // Every path that writes a layer: the frame after is drawn whole and counted so, the one after that in part.
  CHECK(gl_shader_create(LAYER_ID, "vec4 invar_frag(vec2 uv) { return vec4(uv, 0.5, 1.0); }") == 1);
  layer_test_draw(0, 0);
  layer_write_test("layer_render", layer_write_render, 1);
  layer_write_test("shader_run", layer_write_shader, 1);
  layer_write_test("mesh_draw_batch", layer_write_mesh, 1);
  layer_write_test("layer_upload_rgba", layer_write_upload, 1);
  layer_miss_mixed_test();
  // One failing once the layer is no longer what it was forgets what was drawn of it too, as its end does.
  layer_write_test("layer_destroy", layer_write_destroy, 0);
  layer_write_test("layer_render refused", layer_write_render_refused, 0);
  layer_write_test("shader_run refused", layer_write_shader_refused, 0);
  layer_write_test("mesh_draw_batch refused", layer_write_mesh_refused, 0);
  layer_write_test("layer_upload_rgba refused", layer_write_upload_refused, 0);
  gl_shader_destroy(LAYER_ID);
  gl_layer_destroy(LAYER_ID);

  // What stays refused: a layer not there (its id kept), a video stream's picture.
  const int refused[] = {MB_LAYER_TEX + LAYER_ID, MB_STREAM_TEX + 1};
  for (int c = 0; c < 2; c++) {
    glass_forget();
    canvas_invalidate();
    surface_forget();
    cur_w = W; cur_h = H; cur_scale = scale;
    target_fb = fb[0];
    float sc[2 * MB_INST];
    rect_at(sc, 0, 0, W, H, 0, 0.94, 0.95, 0.97, 0, W, H);
    rect_at(sc + MB_INST, LX, LY, LW, LH, 4, 1, 1, 1, refused[c], W, H);
    test_age = 0;
    pictures_missing = 0;
    gl_dirty_add(0, 0, -1, -1);
    tiler_present(sc, 2, 1, 1, 1);
    test_age = 1;
    pictures_missing = 0; // (as if the frame before had missed none: the gate's own answer)
    gl_surface_part_diag_reset();
    gl_dirty_add(90, 220, 10, 8);
    tiler_present(sc, 2, 1, 1, 1);
    MBGlSurfacePartDiag diag;
    gl_surface_part_diag_take(&diag);
    CHECK(dmg_calls == 0 && diag.last_reason == MB_SP_INST_KIND &&
          diag.last_sub == (4u | ((uint32_t)(refused[c] & 0xffffff) << 8)));
  }
  pictures_missing = 0;
  test_age = saved_age;
  glass_forget();
  canvas_invalidate();
  surface_forget();
  printf("gles_render_test: surface_part_layers ok (stale frames seen untold: %d)\n", stale_seen);
}

static void surface_part_diag_test(const GLuint *fb) {
  int saved_age = test_age;
  CHECK(MB_SP_AB_DEFAULT == 6u && gl_surface_part_ab_mask() == MB_SP_AB_DEFAULT);
  glass_forget();
  canvas_invalidate();
  surface_forget();
  pictures_missing = 0;
  cur_w = 150; cur_h = 300; cur_scale = 2;
  target_fb = fb[0];
  float sc[MB_INST];
  rect_at(sc, 0, 0, 150, 300, 0, 1, 0, 0, 0, 150, 300);
  gl_surface_part_diag_reset();
  gl_dirty_add(0, 0, -1, -1);
  tiler_present(sc, 1, 1, 1, 1);
  CHECK(sp_diag.misses == 1 && sp_diag.last_reason == MB_SP_PRECOND);
  CHECK(sp_diag.pre_bits[1] == 1 && sp_diag.pre_bits[2] == 1);
  test_age = 1;
  // Exactly 25% still qualifies. Replay the same 35% damage with each limit.
  gl_dirty_add(0, 0, 37.5, 300);
  tiler_present(sc, 1, 1, 1, 1);
  CHECK(sp_diag.hits == 1);
  const double widths[] = {52.5, 105, 135, 150};
  for (int i = 0; i < 4; i++) {
    if (i & 1) gl_shift_set(0, 0, widths[i], 300, 0, 16);
    else gl_dirty_add(0, 0, widths[i], 300);
    tiler_present(sc, 1, 1, 1, 1);
    CHECK(sp_diag.last_reason == MB_SP_CUR_AREA && sp_diag.cur_area_buckets[i] == 1);
    CHECK(sp_diag.cur_area_shift == (uint32_t)(i + 1) / 2 && sp_diag.cur_area_non_shift == (uint32_t)(i + 2) / 2);
  }
  gl_surface_part_set_ab(MB_SP_AB_ALL);
  gl_dirty_add(0, 0, widths[0], 300);
  tiler_present(sc, 1, 1, 1, 1);
  CHECK(sp_diag.hits == 2 && sp_diag.cur_area_buckets[0] == 1);
  gl_surface_part_set_ab(MB_SP_AB_DEFAULT & ~MB_SP_AB_ADAPTIVE_SHIFT);
  gl_shift_set(0, 0, 45, 300, 0, 16);
  tiler_present(sc, 1, 1, 1, 1);
  CHECK(sp_diag.last_reason == MB_SP_PRECOND && sp_diag.pre_bits[1] == 2);
  gl_surface_part_set_ab(MB_SP_AB_DEFAULT);
  cur_w = 151;
  gl_present_surface(1, 1, 1, 1, NULL, NULL);
  CHECK(sp_diag.pre_bits[14] == 1 && sp_diag.pre_bits[15] == 1 && sp_diag.miss_by_reason[MB_SP_PRECOND] == 3);
  cur_w = 150;
  test_age = saved_age;
  gl_surface_part_diag_reset();
  CHECK(!sp_diag.pre_bits[1] && !sp_diag.cur_area_shift && !sp_diag.cur_area_non_shift && !sp_diag.cur_area_buckets[3]);
  if (!failed) printf("gles_render_test: surface_part_diag ok\n");
}

// Replay the same transition twice from cold, preserving temporal state between frames.
// The first pass always draws whole. The second rotates real buffers at ages 3, 2 and 1.
static void tiler_damage_test(const GLuint *fb) {
  const double saved_dt = ad_fixed_dt;
  const int saved_age = test_age;
  const size_t bytes = (size_t)fb_w * fb_h * 4;
  gl_set_fixed_dt(1.0 / 120.0);
  cur_w = 150; cur_h = 300; cur_scale = 2;
  unsigned char cover[16 * 16];
  memset(cover, 255, sizeof cover);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D_ARRAY, atlas);
  gl_atlas_sub(0, 0, 0, 16, 16, cover);
  enum { GLASS, VEIL, DROP_GLASS, DROP_VEIL, SCROLL, LIMIT, LARGE, INVALID, LEGACY_GLASS };
  for (int mode = GLASS; mode <= LEGACY_GLASS; mode++) {
    unsigned char *cold[7];
    for (int pass = 0; pass < 2; pass++) {
      glass_forget();
      canvas_invalidate();
      surface_forget();
      pictures_missing = 0;
      int last[3] = {-1, -1, -1};
      for (int i = 0; i < 7; i++) {
        int easing = mode == GLASS || mode == VEIL || mode == DROP_GLASS || mode == DROP_VEIL || mode == INVALID || mode == LEGACY_GLASS;
        int slot = easing ? "0012022"[i] - '0' : 0;
        target_fb = fb[slot];
        test_age = last[slot] < 0 ? 0 : i - last[slot];
        last[slot] = i;
        float sc[6 * MB_INST];
        int n = 0;
        double width = mode == LIMIT ? 67.5 : mode == LARGE ? 75 : 60;
        if (easing) {
          double c = i ? 0.02 : 1.0;
          rect_at(sc + n++ * MB_INST, 0, 0, 150, 90, 0, c, c, c, 0, 150, 300);
          if (mode == VEIL || mode == DROP_VEIL) {
            // Bare words served by the scroll edge, without a liquid capsule.
            prog_top_at(sc + n++ * MB_INST, 0, 150, 80, -1, 150, 300);
            if (mode != DROP_VEIL || i < 6) {
              float *w = sc + n++ * MB_INST;
              rect_at(w, 20, 30, 16, 16, 7, 0.1, 0.1, 0.12, 0, 150, 300);
              w[6] = 7; w[14] = w[15] = 16; w[21] = 28; w[22] = 38; w[23] = -(8 * 4096 + 8);
            }
          } else if (mode != DROP_GLASS || i < 5) {
            liquid_at(sc + n * MB_INST, 20, 30, 52, 30, 15, -1, 150, 300, 0);
            sc[n++ * MB_INST + 15] = 1;
            float *ink = sc + n++ * MB_INST;
            rect_at(ink, 38, 37, 16, 16, 0, 0.1, 0.1, 0.1, 0, 150, 300);
            ink[21] = 46; ink[22] = 45; ink[23] = -12;
          }
          if (mode == GLASS || mode == INVALID) {
            // A stationary capsule outside the damage must keep its state.
            liquid_at(sc + n * MB_INST, 80, 230, 52, 30, 15, -2, 150, 300, 0);
            sc[n++ * MB_INST + 15] = 1;
          }
        } else {
          rect_at(sc + n++ * MB_INST, 0, 0, width, 300, 0, 0.2, 0.3, 0.4, 0, 150, 300);
          rect_at(sc + n++ * MB_INST, 4, 20 + i * 8, 40, 20, 0, 1, 0, 0, 0, 150, 300);
          rect_at(sc + n++ * MB_INST, width, 0, 150 - width, 300, 0, 0.2, 0.6, 1, 0, 150, 300);
        }
        if (!pass || i == 0 || (easing && i == 1)) {
          gl_dirty_add(0, 0, -1, -1);
        } else if (easing) {
          CHECK(gl_adaptive_settling() && !dirty_whole && !dirty_n);
          dirty_told = 1;
          if (mode == INVALID) ad_slots[0].hx = 0;
        } else if (mode == SCROLL) {
          gl_dirty_add(0, 0, 60, 8);
          gl_shift_set(0, 0, 60, 300, 0, 16);
        } else {
          gl_dirty_add(0, 0, width, 300);
        }
        gl_surface_part_diag_reset();
        int legacy = pass && mode == LEGACY_GLASS && i >= 2;
        int wide = mode == SCROLL || mode == LIMIT || mode == LARGE;
        if (wide) gl_surface_part_set_ab(MB_SP_AB_ALL);
        if (legacy) gl_surface_part_set_ab(MB_SP_AB_DEFAULT & ~MB_SP_AB_ADAPTIVE_SHIFT);
        tiler_present(sc, n, 1, 1, 1);
        if (legacy || wide) gl_surface_part_set_ab(MB_SP_AB_DEFAULT);
        unsigned char *pixels = pixels_of_fb(target_fb);
        if (!pass) {
          cold[i] = pixels;
          if (i == 6 && (mode == GLASS || mode == VEIL)) CHECK(memcmp(cold[1], cold[i], bytes));
          continue;
        }
        MBGlSurfacePartDiag d;
        gl_surface_part_diag_take(&d);
        if (i >= (easing ? 2 : 1)) {
          // Words are assigned before planning, so their absence is known immediately.
          // Glass is matched during drawing: the first missed update is visible next frame.
          if (i == 6 && (mode == DROP_GLASS || mode == DROP_VEIL)) {
            CHECK(d.last_reason == MB_SP_PRECOND && (d.last_sub & MB_SP_PRE_SETTLING) && !dmg_calls);
            CHECK(!gl_adaptive_settling());
            if (mode == DROP_GLASS) CHECK(!ad_slots[0].active);
            else CHECK(veil_slots[0].who == 0);
          } else if (legacy || mode == INVALID) {
            CHECK(d.pre_bits[8] == 1);
            CHECK(d.last_reason == MB_SP_PRECOND && (d.last_sub & MB_SP_PRE_SETTLING) && !dmg_calls);
          } else if (mode == LARGE) {
            CHECK(d.last_reason == MB_SP_CUR_AREA && d.last_sub == 500 && !dmg_calls);
          } else if (test_age) {
            if (!d.hits) fprintf(stderr, "tiler mode=%d frame=%d reason=%d sub=0x%x\n", mode, i, d.last_reason, d.last_sub);
            CHECK(d.hits == 1 && !d.misses && d.last_reason == MB_SP_HIT && d.last_age == test_age);
            CHECK(dmg_calls == 1 && !dmg_bad && dmg_n > 0);
            // The scroll clip plus surface_part's one-pixel guard at the divider.
            if (mode == SCROLL) CHECK(dmg_n == 1 && dmg_rects[0][0] == 0 && dmg_rects[0][2] == 121);
            if (mode == GLASS) {
              CHECK(ad_slots[0].updated_serial == ad_frame_serial);
              CHECK(ad_slots[1].active && ad_slots[1].cy == 245 && ad_slots[1].seen_serial < ad_frame_serial);
            }
            if (mode == DROP_GLASS && i == 5) {
              CHECK(ad_slots[0].active && ad_slots[0].settle_left > 0);
              CHECK(ad_slots[0].updated_serial + 1 == ad_frame_serial);
            }
            if (mode == VEIL || mode == DROP_VEIL) CHECK(veil_slots[0].updated_serial == ad_frame_serial);
          }
        }
        CHECK(!memcmp(pixels, cold[i], bytes));
        free(pixels);
        free(cold[i]);
      }
    }
  }
  memset(cover, 0, sizeof cover);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D_ARRAY, atlas);
  gl_atlas_sub(0, 0, 0, 16, 16, cover);
  test_age = saved_age;
  gl_set_fixed_dt(saved_dt);
  if (!failed) printf("gles_render_test: tiler_damage ok (glass, veil, scroll, 45/50%%, invalid box, dropped glass and veil)\n");
}

// Real rotating buffers. Replay the same temporal sequence from cold with whole frames
// first. Inject convergence at a known swap, independently of the GPU's fence timing.
static void tiler_redraw_test(const GLuint *fb) {
  double saved_dt = ad_fixed_dt;
  int saved_age = test_age;
  gl_set_fixed_dt(MB_AD_RB_MIN_DT * 0.9);
  cur_w = 150; cur_h = 300; cur_scale = 2;
  for (int buffers = 3; buffers <= 5; buffers += 2) {
    for (int turned = 0; turned <= 1; turned++) {
      unsigned char *cold[18];
      int final = buffers + 7;
      for (int pass = 0; pass <= 1; pass++) {
        glass_forget();
        canvas_invalidate();
        surface_forget();
        pictures_missing = 0;
        surface_run.last_view = 42;
        for (int i = 0; i <= final + 4; i++) {
          target_fb = fb[i ? (i - 1) % buffers : 0];
          test_age = i > buffers ? buffers : 0;
          int step = (i > buffers && i <= final) || i > final + 2;
          int gen = i == final + 3 ? 43 : i == final + 4 ? 0 : 42;
          if (i == final) {
            CHECK(gl_adaptive_settling());
            ad_conv_serial[0] = ad_slots[0].settle_serial;
          }
          gl_surface_part_diag_reset();
          if (pass && step) {
            dmg_calls = dmg_bad = dmg_n = age_target_ops = 0;
            dmg_q0 = age_queries;
            CHECK(gl_adaptive_settling());
            int need = gl_adaptive_step_window_damage(gen, query_age, spy_set_damage);
            CHECK(need == (i != final));
            surface_swapped();
          } else {
            float sc[3 * MB_INST];
            double c = i && i < final + 2 ? 0.02 : 1.0;
            rect_at(sc, 0, 0, 150, 140, 0, c, c, c, 0, 150, 300);
            float *g = sc + MB_INST;
            liquid_at(g, 32, 54, 76, 30, 15, -1, 150, 300, 0);
            g[15] = 1;
            if (turned) {
              g[32] = 0.9f; g[33] = 56; g[34] = 69;
            } else {
              g[23] = -1;
            }
            int mark = i > final ? buffers + 1 : i < buffers ? i : buffers;
            rect_at(sc + 2 * MB_INST, 20, 242, 12, 12, 0, mark * 0.15, 0.3, 0.9, 0, 150, 300);
            if (!pass || i < 2 || i == final + 2) gl_dirty_add(0, 0, -1, -1);
            else gl_dirty_add(20, 242, 12, 12);
            tiler_present(sc, 3, 1, 1, 1);
          }
          unsigned char *pix = pixels_of_fb(target_fb);
          size_t bytes = (size_t)fb_w * fb_h * 4;
          if (!pass) {
            cold[i] = pix;
            if (i == final) CHECK(memcmp(cold[buffers], pix, bytes) != 0);
            continue;
          }
          if (i > buffers && i <= final + 1) {
            MBGlSurfacePartDiag diag;
            gl_surface_part_diag_take(&diag);
            if (!diag.hits) fprintf(stderr, "redraw buffers=%d turned=%d frame=%d reason=%d sub=%x\n",
                                    buffers, turned, i, diag.last_reason, diag.last_sub);
            CHECK(diag.hits == 1 && !diag.misses && diag.last_age == buffers);
            CHECK(dmg_calls == 1 && !dmg_bad && dmg_n > 0);
            CHECK(surface_run.shown >= buffers);
          }
          if (i == final) CHECK(!gl_adaptive_settling());
          if (i > final + 2) CHECK(!dmg_calls && surface_run.shown == (gen ? 1 : 0));
          CHECK(memcmp(pix, cold[i], bytes) == 0);
          free(pix);
          free(cold[i]);
        }
      }
    }
  }
  gl_set_fixed_dt(saved_dt);
  test_age = saved_age;
  if (!failed) printf("gles_render_test: tiler_redraw ok (3/5 buffers, tail, rotation, convergence, UI, generation)\n");
}

// GLSurfaceView swaps even on atlas loss. The back buffer here starts with unrelated pixels. Replaying the
// retained instances must reproduce the first buffer byte for byte, and leave no damage history for recovery.
static void atlas_swap_test(EGLDisplay dpy, EGLContext ctx, const EGLSurface *pb) {
  CHECK(eglMakeCurrent(dpy, pb[0], pb[0], ctx));
  cur_h = fb_h;
  GLuint saved = atlas;
  int side = gl_atlas_side[0], physical = gl_atlas_tex_side[0], most = gl_atlas_fail_most[0];
  uint64_t written[MB_ATLAS_PAGES_MOST];
  memcpy(written, gl_atlas_written_plots[0], sizeof written);
  atlas = gl_atlas_first(0, 1024, gl_max_2d, gl_max_3d, MB_ATLAS, 1);
  // Cold start at a constant size. The first upload already needs a 4096 square and gets GL_INVALID_VALUE.
  sim_reject_3d_over = 2048;
  CHECK(!gl_atlas_prepare_upload(0, 2200, 64, 16, 16) && gl_atlas_side_for(0) == 2048);
  handed_frame got;
  fm_shown(0);
  fm_made_frame(NULL, 0, cur_w, cur_h, 1, 0, 0);
  CHECK(fm_publish() && fm_take(&got));
  fm_reject(&got, 1, 0);
  unsigned char *clear = pixels_of_fb(0);
  CHECK(clear[3] == 0 && !fm_shown_ok);
  free(clear);
  CHECK(eglSwapBuffers(dpy, pb[0]));
  uint8_t mask[16 * 16];
  memset(mask, 255, sizeof mask);
  CHECK(gl_atlas_sub(0, 64, 64, 16, 16, mask));
  float row[MB_INST];
  rect_at(row, 16, 32, 16, 16, 1, 0, 0, 1, 0, cur_w, cur_h);
  row[12] = row[13] = 64;
  row[14] = row[15] = 16;
  gl_dirty_add(0, 0, -1, -1);
  gl_present(row, 1, 1, 1, 1);
  fm_shown(1);
  unsigned char *ref = pixels_of_fb(0);
  CHECK(ref[((fb_h - 41) * fb_w + 24) * 4] == 0);
  CHECK(eglSwapBuffers(dpy, pb[0]));
  CHECK(eglMakeCurrent(dpy, pb[1], pb[1], ctx));
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  glDisable(GL_SCISSOR_TEST);
  glClearColor(0, 1, 0, 1);
  glClear(GL_COLOR_BUFFER_BIT);
  fm_made_frame((double[]){0, 0, 2, 2}, 1, cur_w, cur_h, 1, 0, 0);
  CHECK(fm_publish() && fm_take(&got));
  CHECK(got.was_shown && !fm_shown_ok);
  sim_reject_3d_over = 1024;
  CHECK(!gl_atlas_pages(0, 2));
  sim_reject_3d_over = 0;
  fm_reject(&got, 1, 1);
  unsigned char *replay = pixels_of_fb(0);
  CHECK(!max_pixel_diff(ref, replay, (size_t)fb_w * fb_h * 4));
  CHECK(!fm_shown_ok && !canvas_ok && !surface_run.shown && !dirty_told && !shift_has);
  CHECK(eglSwapBuffers(dpy, pb[1]));
  // The CPU still has a picture after resize or a context change. Its old glyphs are not usable.
  CHECK(fbuf && kept_count == 1);
  fm_reject(&got, 1, 0);
  clear = pixels_of_fb(0);
  CHECK(clear[((fb_h - 41) * fb_w + 24) * 4 + 3] == 0);
  free(clear);
  glDeleteTextures(1, &atlas);
  atlas = saved;
  gl_atlas_side[0] = side;
  gl_atlas_tex_side[0] = physical;
  gl_atlas_fail_most[0] = most;
  memcpy(gl_atlas_written_plots[0], written, sizeof written);
  free(replay);
  free(ref);
  CHECK(glGetError() == GL_NO_ERROR);
}

// Real default framebuffer, including the viewport above a keyboard. Rotate to a second
// pbuffer for the intervening swap when repairing a buffer two frames old.
static void surface_uncached_test(EGLDisplay dpy, EGLConfig cfg, EGLContext ctx) {
  enum { TOP, BOTTOM, KEYBOARD, LIQUID, LARGE, HISTORY, MIXED };
  const char *names[] = {"top", "bottom", "keyboard", "liquid", "large", "history", "mixed"};
  int sw = fb_w, sh = fb_h, so = offscreen, sp = gl_parts_whole, saved_age = test_age;
  int svhp = vhp, svy0 = vy0;
  double w = cur_w, h = cur_h, scale = cur_scale;
  GLuint saved = target_fb;
  const EGLint attrs[] = {EGL_WIDTH, 351, EGL_HEIGHT, 805, EGL_NONE};
  EGLSurface pb[2];
  for (int i = 0; i < 2; i++) {
    pb[i] = eglCreatePbufferSurface(dpy, cfg, attrs);
    CHECK(pb[i] != EGL_NO_SURFACE);
  }
  target_fb = 0;
  offscreen = 0;
  gl_parts_whole = 1;
  fb_w = cur_w = 351;
  fb_h = 805;
  cur_scale = 1;
  for (int c = TOP; c <= MIXED; c++) {
    cur_h = c == KEYBOARD ? 575 : 805;
    int last = c == HISTORY ? 2 : 1;
    int bottom = c == BOTTOM || c == KEYBOARD;
    int liquid = c == LIQUID || c == LARGE || c == MIXED;
    double y = bottom ? cur_h - 28 : liquid ? 385 : 18;
    surface_forget();
    canvas_invalidate();
    glass_forget();
    for (int i = 0; i <= last; i++) {
      EGLSurface surface = pb[c == HISTORY && i == 1];
      CHECK(eglMakeCurrent(dpy, surface, surface, ctx));
      float sc[8 * MB_INST];
      int n = 0;
      rect_at(sc + n++ * MB_INST, 0, 0, cur_w, cur_h, 0, 0.85, 0.8, 0.7, 0, cur_w, cur_h);
      rect_at(sc + n++ * MB_INST, 86, y, 19, 12, 0, i && c != HISTORY ? 0.9 : 0.1, 0.3, 0.6, 0, cur_w, cur_h);
      if (!liquid || c == MIXED) {
        float *a = sc + n++ * MB_INST;
        chain_progressive_at(a, bottom ? cur_h - 50 : 0, 50, !bottom, -1, 0);
        a[2] = a[18] = cur_w;
        a[19] = cur_h;
      }
      if (liquid)
        liquid_at(sc + n++ * MB_INST, 50, 370, c == LARGE ? 290 : 96, c == LARGE ? 400 : 42,
                  18, -2, cur_w, cur_h, 0);
      // Changes above the first glass leave its capture reusable. Evict it only on
      // the last history frame, whose own damage is far from the previous mark.
      if (c == HISTORY || c == MIXED) {
        rect_at(sc + n++ * MB_INST, 80, 16, 8, 8, 0, i ? 1 : 0, 0, 0, 0, cur_w, cur_h);
        if (i == 1) gl_dirty_add(79, 15, 10, 10);
      }
      if (c == HISTORY && i == last) {
        slots_invalidate();
        rect_at(sc + n++ * MB_INST, 60, 510, 8, 8, 0, 0, 0, 1, 0, cur_w, cur_h);
        gl_dirty_add(59, 509, 10, 10);
      } else if (!i) gl_dirty_add(0, 0, -1, -1);
      else if (c != HISTORY) gl_dirty_add(85, y - 1, 21, 14);
      test_age = i == last ? last : 0;
      gl_surface_part_diag_reset();
      int before = blurs_made;
      tiler_present(sc, n, 1, 1, 1);
      if (i != last) continue;
      MBGlSurfacePartDiag d;
      gl_surface_part_diag_take(&d);
      int made = blurs_made - before;
      unsigned char *got = pixels_of_fb(0);
      glass_forget();
      gl_dirty_add(0, 0, -1, -1);
      gl_present(sc, n, 1, 1, 1);
      unsigned char *cold = pixels_of_fb(0);
      int diff = max_pixel_diff(got, cold, (size_t)fb_w * fb_h * 4);
      free(cold);
      free(got);
      printf("surface_uncached %s hits=%u glass_plan=%u age_range=%u cur_area=%u blurs=%d max_diff=%d/255\n",
             names[c], d.hits, d.miss_by_reason[MB_SP_GLASS_PLAN], d.miss_by_reason[MB_SP_AGE_RANGE],
             d.miss_by_reason[MB_SP_CUR_AREA], made, diff);
      CHECK(diff == 0 && glGetError() == GL_NO_ERROR);
      CHECK(!d.miss_by_reason[MB_SP_GLASS_PLAN] && !d.miss_by_reason[MB_SP_AGE_RANGE]);
      if (c == LARGE) CHECK(!d.hits && d.miss_by_reason[MB_SP_CUR_AREA] == 1);
      else {
        CHECK(d.hits == 1 && dmg_calls == 1 && !dmg_bad && made == 1);
        if (c == HISTORY || c == MIXED) {
          CHECK(dmg_n == 2);
          int top_width = 0;
          for (int j = 0; j < dmg_n; j++)
            if (dmg_rects[j][1] + dmg_rects[j][3] > fb_h - 16) top_width = dmg_rects[j][2];
          CHECK(c == HISTORY ? top_width == fb_w : top_width == 12);
        }
        if (c == KEYBOARD) CHECK(dmg_rects[0][1] == 230);
      }
    }
  }
  atlas_swap_test(dpy, ctx, pb);
  CHECK(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));
  for (int i = 0; i < 2; i++) eglDestroySurface(dpy, pb[i]);
  surface_forget();
  glass_forget();
  canvas_invalidate();
  test_age = saved_age;
  fb_w = sw; fb_h = sh; offscreen = so; gl_parts_whole = sp;
  vhp = svhp; vy0 = svy0;
  cur_w = w; cur_h = h; cur_scale = scale;
  target_fb = saved;
  glBindFramebuffer(GL_FRAMEBUFFER, saved);
}

static void surface_age_test(void) {
  GLuint fb[AGE_BUFFERS], tex[AGE_BUFFERS], saved = target_fb;
  int saved_off = offscreen;
  offscreen = 0;
  gl_parts_whole = 1;
  glGenFramebuffers(AGE_BUFFERS, fb);
  glGenTextures(AGE_BUFFERS, tex);
  for (int i = 0; i < AGE_BUFFERS; i++) {
    glBindTexture(GL_TEXTURE_2D, tex[i]);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
    glBindFramebuffer(GL_FRAMEBUFFER, fb[i]);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex[i], 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
  }
  SEG(age_rotations) {
    // Double, triple and quadruple buffering: a frame drawn whole starts the run, and what each frame after it changed
    // is kept, so a buffer older than one frame is repaired as soon as the frames since it are known.
    age_sequence(fb, "010101010101", NULL, "..++++++++++", 1, '.');
    age_sequence(fb, "012012012012", NULL, "...+++++++++", 1, '.');
    age_sequence(fb, "012301230123", NULL, "....++++++++", 1, '.');
    // Rotation changes, including age 1, an age of 5 (within SURFACE_HIST_MAX: repaired in part), and an age of 12
    // (beyond it: drawn whole, MB_SP_AGE_RANGE) with the run going on at once after it.
    age_sequence(fb, "0123012301122211111100111", NULL, "....++++++++++++++++.++++", 1, '.');
    CHECK(!strcmp(age_range_at, "-RRR----------------R----"));
  }
  SEG(age_many_buffers) {
    // Five and eight buffers in turn, as 120 Hz EGL swapchains of 5+ buffers give: each buffer's age 5 or 8 every
    // frame, repaired in part once the run holds that many frames (and byte-for-byte as drawn whole).
    age_sequence(fb, "012340123401234", NULL, ".....++++++++++", 1, '.');
    CHECK(!strcmp(age_range_at, "-RRRR----------"));
    age_sequence(fb, "012340123401234012340123401234", NULL, ".....+++++++++++++++++++++++++", 1, 'c');
    age_sequence(fb, "0123456701234567", NULL, "........++++++++", 1, '.');
    CHECK(!strcmp(age_range_at, "-RRRRRRR--------"));
    age_sequence(fb, "012345670123456701234567", NULL, "........++++++++++++++++", 1, 'm');
    // Nine buffers: an age of 9 is beyond the history kept, every frame drawn whole and counted as MB_SP_AGE_RANGE (the
    // first, uncached glass covering 38%, as MB_SP_CUR_AREA; the eight after it, of age 0, as MB_SP_AGE_RANGE too); the run
    // kept all along, so two buffers in turn after it repair in part at once.
    age_sequence(fb, "012345678012345678", NULL, "..................", 1, '.');
    CHECK(!strcmp(age_range_at, "-RRRRRRRRRRRRRRRRR"));
    CHECK(age_seq_misses[MB_SP_AGE_RANGE] == 17 && age_seq_misses[MB_SP_CUR_AREA] == 1);
    for (int k = 0; k < 11; k++)
      if (k != MB_SP_AGE_RANGE && k != MB_SP_CUR_AREA) CHECK(age_seq_misses[k] == 0);
    age_sequence(fb, "01234567801234567878787878", NULL, "..................++++++++", 1, '.');
    CHECK(!strcmp(age_range_at, "-RRRRRRRRRRRRRRRRR--------"));
    CHECK(age_seq_misses[MB_SP_AGE_RANGE] == 17 && age_seq_misses[MB_SP_CUR_AREA] == 1 &&
          age_seq_misses[MB_SP_GLASS_PLAN] == 0 && age_seq_misses[MB_SP_HIT] == 0);
  }
  SEG(age_events) {
    age_sequence(fb, "000000000000", "...0..-..G..", ".++.++..+.++", 1, '.');
    // A moved rectangle, a changed ground or light, the left edge and keyboard overlap.
    age_sequence(fb, "000000000000000000000", "...MM.EE.B..L..K..S..", ".++++++++..+..+..+..+", 0, '.');
    // Re-entry, resize, a missing swap report, an unshown take, a discarded frame and an overwritten one.
    age_sequence(fb, "000000000000000000", "...A.C.X.R.D..J...", ".++.+.++..+.++.+++", 0, '.');
    // Excessive damage, multiple parts, transparency, native picture, absent texture and a nonlocal layer.
    age_sequence(fb, "0000000000000000000000", "...W..2..O..V..P...N..", ".++.+++++..+..+..++.++", 0, '.');
    // Two frames also servicing redraws, then a different view and a return after unobserved swaps.
    age_sequence(fb, "000000000000", "...ZZ..Y.Y..", ".++...+.+.++", 1, '.');
    // Dynamic settling, then a reported failure and recovery. No queries until glass is valid again.
    age_sequence(fb, "0000000000", "...U..Q...", ".++.++..++", 1, '.');
    // A shift on a tiler drawn whole straight onto the surface, no canvas: the frame after it is drawn in part at once.
    age_sequence(fb, "000000000000", "...F......T.", ".++.++++++.+", 0, '.');
  }
  SEG(age_typing) {
    // Typing: the caret moves right and down a line, leaving a glyph, in each rotation, over the scene's glass.
    age_sequence(fb, "010101010101010101010101", NULL, "..++++++++++++++++++++++", 1, 'c');
    age_sequence(fb, "012012012012012012012012", NULL, "...+++++++++++++++++++++", 1, 'c');
    age_sequence(fb, "012301230123012301230123", NULL, "....++++++++++++++++++++", 1, 'c');
    // A message streaming in, growing down a line a frame.
    age_sequence(fb, "012012012012012012012012", NULL, "...+++++++++++++++++++++", 1, 's');
    age_sequence(fb, "010101010101010101010101", NULL, "..++++++++++++++++++++++", 0, 's');
    // Marks apart changing in turn: what the frames since the buffer's changed, together.
    age_sequence(fb, "012301230123012301230123", NULL, "....++++++++++++++++++++", 1, 'm');
    age_sequence(fb, "012012012012012012012012", NULL, "...+++++++++++++++++++++", 0, 'm');
    // Large squares moving a point a frame: what four buffers lack overlaps, merged into one part, the passes drawn all
    // told held to the budget.
    age_sequence(fb, "012301230123012301230123", NULL, "....++++++++++++++++++++", 0, 'o');
    age_sequence(fb, "012301230123012301230123", NULL, "....++++++++++++++++++++", 1, 'o');
  }
  SEG(age_unasked) {
    // A buffer whose age cannot be asked (another surface current): nothing recorded, the next frame drawn whole.
    age_sequence(fb, "000000000000", "...?....?...", ".++..+++..++", 1, '.');
    age_sequence(fb, "012012012012", "....?.......", "...+....++++", 1, 'c');
    // A frame drawn whole, its run begun again (a new surface, glass forgotten), then at once one drawn in part.
    age_sequence(fb, "000000000000", "..C..G..C...", ".+.++.++.+++", 1, 'c');
    // None of age 0, a new surface, over another app, excessive damage or a shift ever tells the surface of damage.
    age_sequence(fb, "000000000000000000", "...0..C..O..W..F..", ".++.++.++..+.++.++", 0, 'c');
    surface_part_gate_fixes_test(fb);
    surface_part_layers_test(fb);
    surface_part_diag_test(fb);
    tiler_damage_test(fb);
    tiler_redraw_test(fb);
  }
  SEG(age_large_change) {
    gl_surface_part_set_ab(MB_SP_AB_ALL);
    // Four buffers while typing: a frame changing over a third of the view (within SURFACE_PART_MAX_AREA) drawn in part
    // at once, and the three after it too, what they repair (its change and theirs) still within it.
    age_sequence(fb, "012301230123012301230123", ".........H..............", "....++++++++++++++++++++", 1, 'c');
    CHECK(!strcmp(age_range_at, "-RRR--------------------") && age_seq_misses[MB_SP_CUR_AREA] == 0);
    // Half the view: drawn whole, and so is each of the three after it, whose buffer lacks that frame's change too; the
    // fourth, whose buffer holds that frame, drawn in part.
    age_sequence(fb, "012301230123012301230123", ".........W..............", "....+++++....+++++++++++", 1, 'c');
    CHECK(age_seq_misses[MB_SP_CUR_AREA] == 1);
    CHECK(!strcmp(age_range_at, "-RRR------RRR-----------"));
    // As much with the ground changed (the frame after it changing it back; no glass, which eases after a ground change
    // through frames of its own), or the glass's captures forgotten: the run begun again, never built on.
    // (MB_SP_RUN_KEY twice: the first frame, with no glass to plan, has no run yet; the frame changing the ground back)
    age_sequence(fb, "012301230123012301230123", ".........b..............", "....+++++.....++++++++++", 0, 'c');
    CHECK(!strcmp(age_range_at, "-RRR-------RRR----------") && age_seq_misses[MB_SP_CUR_AREA] == 1 &&
          age_seq_misses[MB_SP_RUN_KEY] == 2);
    age_sequence(fb, "012301230123012301230123", ".........g..............", "....+++++....+++++++++++", 1, 'c');
    CHECK(!strcmp(age_range_at, "-RRR------RRR-----------") && age_seq_misses[MB_SP_CUR_AREA] == 1);
    gl_surface_part_set_ab(MB_SP_AB_DEFAULT);
  }
  surface_forget();
  glass_forget();
  canvas_invalidate();
  glDeleteFramebuffers(AGE_BUFFERS, fb);
  glDeleteTextures(AGE_BUFFERS, tex);
  glBindFramebuffer(GL_FRAMEBUFFER, saved);
  target_fb = saved;
  gl_parts_whole = 0;
  offscreen = saved_off;
}

// A previous view's GL thread can report its swap after another view has drawn.
// Creation and join order all accesses even on a renderer that wrongly shares the run.
static void *late_surface_swap(void *arg) {
  int *isolated = arg;
  *isolated = !surface_run.shown && !surface_run.pending;
  surface_run.pending = 2;
  surface_swapped();
  *isolated &= surface_run.shown == 2 && !surface_run.pending;
  surface_forget();
  return NULL;
}

static void surface_thread_test(void) {
  pthread_t old;
  int isolated = 0;
  surface_run.shown = 3;
  surface_run.pending = 4;
  int err = pthread_create(&old, NULL, late_surface_swap, &isolated);
  CHECK(!err);
  if (err) return;
  CHECK(!pthread_join(old, NULL));
  CHECK(isolated);
  CHECK(surface_run.shown == 3 && surface_run.pending == 4);
  surface_swapped();
  CHECK(surface_run.shown == 4 && !surface_run.pending);
  surface_forget();
}

// shift_trim: a scroll's copy (canvas_shift_blit) leaves out what the parts redrawn right after cover across a strip
// whole, the result the same as the frame drawn cold and whole, byte for byte (RGBA), the canvas copied into filled
// with magenta first so a pixel neither copied nor redrawn shows. A page (150 x 300 pt @2x) of rows scrolling in a
// box between a fixed top bar, a fixed foot and a fixed bar at the right.
enum { TRIM_GLASS = 1, TRIM_OVER = 2, TRIM_NO_SIDE = 4 };
static int trim_scene(float *sc, double sx, double sy, double h, int flags) {
  const double w = 150;
  int n = 0, over = flags & TRIM_OVER;
  if (!over) rect_at(sc + n++ * MB_INST, 0, 0, w, h, 0, 0.94, 0.95, 0.97, 0, w, h);
  for (int i = 0; i < 16; i++) {
    float *a = sc + n++ * MB_INST;
    rect_at(a, 8 + (i % 3) * 6 - sx, 4 + i * 22 - sy, 100 + (i % 4) * 4, 16, 0, 0.2 + 0.05 * (i % 5),
            0.45 + 0.04 * (i % 7), 0.85 - 0.05 * (i % 6), 0, w, h);
    a[4] = 4 + (i % 3);
    if (over) a[11] = 0.6f;
    float *t = sc + n++ * MB_INST;
    rect_at(t, 14 + (i % 3) * 6 - sx, 9 + i * 22 - sy, 40 + (i % 5) * 7, 5, 0, 0.05, 0.05, 0.05, 0, w, h);
    if (over) t[11] = 0.8f;
  }
  float *bar = sc + n++ * MB_INST;
  rect_at(bar, 0, 0, w, 24, 0, 0.98, 0.9, 0.8, 0, w, h);
  if (over) bar[11] = 0.5f;
  bar = sc + n++ * MB_INST;
  rect_at(bar, 0, h - 24, w, 24, 0, 0.8, 0.9, 0.98, 0, w, h);
  if (over) bar[11] = 0.5f;
  if (!(flags & TRIM_NO_SIDE)) {
    bar = sc + n++ * MB_INST;
    rect_at(bar, 142, 20, 6, h - 40, 0, 0.3, 0.3, 0.3, 0, w, h);
    bar[4] = 3;
  }
  if (flags & TRIM_GLASS) {
    // (one over the rows, its capture made again as they move; one over the foot alone, the same each frame)
    liquid_at(sc + n++ * MB_INST, 20, 26, 60, 22, 11, -31, w, h, 0);
    liquid_at(sc + n++ * MB_INST, 40, h - 21, 70, 18, 9, -32, w, h, 0);
  }
  return n;
}

// The pixels canvas_shift_blit copied before it left anything out: its outer strips and the interior moved.
static double shift_untrimmed_px(void) {
  int vh = gl_view_height();
  int bx0 = (int)ceil(shift_cx * cur_scale - 1.0e-6), by0 = (int)ceil(shift_cy * cur_scale - 1.0e-6);
  int bx1 = (int)floor((shift_cx + shift_cw) * cur_scale + 1.0e-6);
  int by1 = (int)floor((shift_cy + shift_ch) * cur_scale + 1.0e-6);
  if (bx0 < 0) bx0 = 0;
  if (by0 < 0) by0 = 0;
  if (bx1 > fb_w) bx1 = fb_w;
  if (by1 > vh) by1 = vh;
  double bw = bx1 - bx0, bh = by1 - by0;
  return (double)fb_w * fb_h - bw * bh + (bw - abs(shift_dx_px)) * (bh - abs(shift_dy_px));
}

static void trim_poison(GLuint fb) {
  glBindFramebuffer(GL_FRAMEBUFFER, fb);
  glDisable(GL_SCISSOR_TEST);
  glClearColor(1, 0, 1, 1);
  epoxy_glClear(GL_COLOR_BUFFER_BIT);
}

typedef struct {
  const char *name;
  int offscreen, flags;
  double h;              // the app's height (pt): under 300, the soft keyboard under it
  double clip[4];        // what scrolls
  double step_x, step_y; // the content's move each frame (pt)
  int n_dirty;
  double dirty[4][4];    // said each scroll frame, besides nothing else
  int whole_after;       // 1: shift said with the whole frame dirty; 2: shift said with pictures missing
  double want_px;        // > 0: the pixels the copy must write, worked out by hand
} trim_case;

static float sc_empty_dummy[MB_INST];

static void shift_trim_case(const trim_case *c) {
  const double scale = 2;
  static float sc[64 * MB_INST];
  offscreen = c->offscreen;
  over_other = (c->flags & TRIM_OVER) != 0;
  gl_parts_whole = 0;
  cur_w = 150;
  cur_h = c->h;
  cur_scale = scale;
  double clear[3] = {0.94, 0.95, 0.97};
  size_t bytes = (size_t)fb_w * fb_h * 4;
  // the frame cold and whole where the content has moved two steps
  mb_render_trim();
  glass_forget();
  gl_adaptive_reset();
  int n = trim_scene(sc, 2 * c->step_x, 2 * c->step_y, c->h, c->flags);
  mb_host_render_dirty(0, 0, -1, -1);
  gl_present(sc, n, clear[0], clear[1], clear[2]);
  unsigned char *ref = pixels_of_fb(target_fb);
  // its start, a step, and the step measured: the canvas it is copied into magenta
  mb_render_trim();
  glass_forget();
  gl_adaptive_reset();
  double before = 0, after = 0;
  int blits = 0;
  for (int f = 0; f < 3; f++) {
    n = trim_scene(sc, f * c->step_x, f * c->step_y, c->h, c->flags);
    if (f == 0) {
      // (a part only: a window's canvas made and drawn whole; offscreen, the target)
      if (c->offscreen) mb_host_render_dirty(0, 0, -1, -1);
      else mb_host_render_dirty(0, 0, 10, 10);
    } else {
      mb_host_render_scroll_shift(c->clip[0], c->clip[1], c->clip[2], c->clip[3], (int32_t)(-c->step_x * scale),
                                  (int32_t)(-c->step_y * scale));
      for (int i = 0; i < c->n_dirty; i++)
        mb_host_render_dirty(c->dirty[i][0], c->dirty[i][1], c->dirty[i][2], c->dirty[i][3]);
      if (f == 2 && c->whole_after == 1) mb_host_render_dirty(0, 0, -1, -1);
    }
    if (f == 2) {
      CHECK(canvas_ok && canvas_fb2);
      trim_poison(canvas_fb2);
      if (c->whole_after == 2) pictures_missing = 1;
      before = shift_untrimmed_px();
      canvas_blit_n = 0;
      canvas_blit_px = 0;
    }
    gl_present(sc, n, clear[0], clear[1], clear[2]);
    if (f == 1) CHECK(canvas_ok && canvas_fb2);
  }
  after = canvas_blit_px;
  blits = canvas_blit_n;
  unsigned char *got = pixels_of_fb(target_fb);
  int diff = 0, magenta = 0;
  for (size_t i = 0; i < bytes; i += 4) {
    diff += memcmp(got + i, ref + i, 4) != 0;
    magenta += got[i] == 255 && got[i + 1] == 0 && got[i + 2] == 255 && got[i + 3] == 255;
  }
  if (c->whole_after) {
    printf("gles_render: shift_trim %s: shift blits=%d diff=%d/%d\n", c->name, blits, diff, fb_w * fb_h);
    CHECK(blits == 0);
  } else {
    printf("gles_render: shift_trim %s: blit px untrimmed=%.0f trimmed=%.0f (-%.1f%%) blits=%d diff=%d/%d magenta=%d\n",
           c->name, before, after, 100.0 * (before - after) / before, blits, diff, fb_w * fb_h, magenta);
    CHECK(after < before && blits > 0);
    if (c->want_px > 0) CHECK(after == c->want_px);
  }
  CHECK(diff == 0 && magenta == 0);
  free(got);
  free(ref);
  over_other = 0;
  pictures_missing = 0;
  mb_render_trim();
  CHECK(glGetError() == GL_NO_ERROR);
}

// shift_trim_quad: bare adaptive quads (kind 18) after liquid glass sample a box of their own, which grows the glass's
// capture (grab_of): the part the glass is in must grow over that box (glass_damage.h) where the capture is not probed
// (settling; a frame whose app's height changed), or its capture reads the other part before it is redrawn, what the
// copy left out for it. Each `variant` drawn twice, its last frame whole and then scrolled, compared byte for byte:
// 0: a window's canvas (a desktop's, !gl_parts_whole) while settling; 1: offscreen, the app 1 pt shorter until the last
// frame, the canvas copied into magenta.
static int quad_scene(float *sc, int f) {
  const double w = 150, h = 300;
  static const double grey[3] = {1, 0.01, 0.02};
  int n = 0;
  if (f == 0) rect_at(sc + n++ * MB_INST, 0, 250, w, 48, 0, 1, 1, 1, 0, w, h);
  rect_at(sc + n++ * MB_INST, 20, 26, 60, 22, 0, grey[f], grey[f], grey[f], 0, w, h);
  liquid_at(sc + n++ * MB_INST, 20, 26, 60, 22, 11, -31, w, h, 0);
  if (f == 2) {
    float *q = sc + n++ * MB_INST;
    rect_at(q, 40, 277, 20, 20, 18, 1, 1, 1, 0, w, h);
    q[4] = 15;
    q[12] = 0; q[13] = 0; q[14] = 1; q[15] = 0;
    q[36] = 1; q[37] = 1; q[38] = 0; q[39] = 1;
    q[21] = 50; q[22] = 287; q[23] = -10;
  }
  return n;
}

static void shift_trim_quad_case(int variant) {
  float sc[8 * MB_INST];
  int saved_pw = gl_parts_whole;
  double saved_dt = ad_fixed_dt;
  unsigned char *px[2] = {NULL, NULL};
  int blits = 0, magenta = 0;
  gl_set_fixed_dt(1.0 / 120.0);
  for (int run = 0; run < 2; run++) {
    offscreen = variant;
    gl_parts_whole = 0;
    cur_w = 150;
    cur_scale = 2;
    mb_render_trim();
    glass_forget();
    gl_adaptive_reset();
    for (int f = 0; f < 3; f++) {
      cur_h = variant && f < 2 ? 299 : 300;
      int n = quad_scene(sc, f);
      if (f == 2) {
        if (!variant) __atomic_store_n(&ad_settling, 1, __ATOMIC_RELEASE);
        if (run && variant) {
          CHECK(canvas_ok && canvas_fb2);
          trim_poison(canvas_fb2);
        }
        canvas_blit_n = 0;
      }
      if (f == 2 && !run) {
        mb_host_render_dirty(0, 0, -1, -1);
      } else if (variant && f == 0) {
        mb_host_render_dirty(0, 0, -1, -1);
      } else {
        mb_host_render_scroll_shift(0, 90, 150, 160, 0, -16);
        if (f) mb_host_render_dirty(0, 0, 150, 60);
        mb_host_render_dirty(0, 240, 150, 60);
      }
      gl_present(sc, n, 0, 0, 0);
    }
    if (run) blits = canvas_blit_n;
    px[run] = pixels_of_fb(target_fb);
    __atomic_store_n(&ad_settling, 0, __ATOMIC_RELEASE);
  }
  size_t bytes = (size_t)fb_w * fb_h * 4;
  int diff = 0;
  for (size_t i = 0; i < bytes; i += 4) {
    diff += memcmp(px[0] + i, px[1] + i, 4) != 0;
    magenta += px[1][i] == 255 && px[1][i + 1] == 0 && px[1][i + 2] == 255 && px[1][i + 3] == 255;
  }
  printf("gles_render: shift_trim quad_%s: shift blits=%d diff=%d/%d magenta=%d\n", variant ? "offscreen_resized" : "window_settling",
         blits, diff, fb_w * fb_h, magenta);
  // (blits: 0 once the glass's part has grown over the quad's box and with it the foot's part, the frame whole)
  CHECK(diff == 0 && magenta == 0);
  free(px[0]);
  free(px[1]);
  gl_set_fixed_dt(saved_dt);
  gl_parts_whole = saved_pw;
  cur_h = 300;
  mb_render_trim();
  CHECK(glGetError() == GL_NO_ERROR);
}

// shift_trim_no_ui: the UI program not to be had (its first compile failed) in a frame drawn in parts after a copy:
// each part cleared to the ground still, nothing the copy left out shown as it was (magenta), the frame known to miss
// pictures and the canvas not kept.
static void shift_trim_no_ui_case(int off) {
  const trim_case *c = &(const trim_case){"no_ui", off, 0, 300, {0, 24, 140, 252}, 0, 8, 3,
                                          {{0, 0, 150, 40}, {0, 250, 150, 50}, {140, 0, 10, 300}}, 0, 0};
  offscreen = off;
  over_other = 0;
  gl_parts_whole = 0;
  cur_w = 150;
  cur_h = 300;
  cur_scale = 2;
  mb_render_trim();
  glass_forget();
  kprog saved = {0};
  for (int f = 0; f < 3; f++) {
    if (f == 0) {
      if (off) mb_host_render_dirty(0, 0, -1, -1);
      else mb_host_render_dirty(0, 0, 10, 10);
    } else {
      mb_host_render_scroll_shift(c->clip[0], c->clip[1], c->clip[2], c->clip[3], 0, -16);
      for (int i = 0; i < c->n_dirty; i++)
        mb_host_render_dirty(c->dirty[i][0], c->dirty[i][1], c->dirty[i][2], c->dirty[i][3]);
    }
    if (f == 2) {
      CHECK(canvas_ok && canvas_fb2 && progs[MB_PROG_UI].p);
      trim_poison(canvas_fb2);
      saved = progs[MB_PROG_UI];
      memset(&progs[MB_PROG_UI], 0, sizeof progs[MB_PROG_UI]);
      prog_failed[MB_PROG_UI] = 1;
      canvas_blit_n = 0;
    }
    gl_present(sc_empty_dummy, 0, 0, 0, 0);
  }
  int blits = canvas_blit_n, missing = pictures_missing, kept = canvas_ok;
  progs[MB_PROG_UI] = saved;
  prog_failed[MB_PROG_UI] = 0;
  unsigned char *got = pixels_of_fb(target_fb);
  int magenta = 0;
  for (size_t i = 0; i < (size_t)fb_w * fb_h * 4; i += 4)
    magenta += got[i] == 255 && got[i + 1] == 0 && got[i + 2] == 255 && got[i + 3] == 255;
  printf("gles_render: shift_trim no_ui_%s: shift blits=%d magenta=%d pictures_missing=%d canvas_ok=%d\n",
         off ? "offscreen" : "window", blits, magenta, missing, kept);
  CHECK(blits > 0 && magenta == 0 && missing && !kept);
  free(got);
  pictures_missing = 0;
  mb_render_trim();
  CHECK(glGetError() == GL_NO_ERROR);
}

static void shift_trim_test(void) {
  int f0 = failed;
  int saved_w = fb_w, saved_h = fb_h, saved_off = offscreen, saved_pw = gl_parts_whole;
  double saved_cw = cur_w, saved_ch = cur_h, saved_sc = cur_scale;
  GLuint saved_target = target_fb;
  fb_w = 300;
  fb_h = 600;
  GLuint tex, fb;
  glGenTextures(1, &tex);
  glBindTexture(GL_TEXTURE_2D, tex);
  glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
  glGenFramebuffers(1, &fb);
  glBindFramebuffer(GL_FRAMEBUFFER, fb);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
  CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
  target_fb = fb;
  // (the bars along the top and the foot and the one at the right said each frame, the strip the rows leave in them)
  static const trim_case cases[] = {
      {"window_vertical", 0, 0, 300, {0, 24, 140, 252}, 0, 8, 3, {{0, 0, 150, 40}, {0, 250, 150, 50}, {140, 0, 10, 300}}, 0, 0},
      {"offscreen_vertical", 1, 0, 300, {0, 24, 140, 252}, 0, 8, 3, {{0, 0, 150, 40}, {0, 250, 150, 50}, {140, 0, 10, 300}}, 0, 0},
      {"window_back", 0, 0, 300, {0, 24, 140, 252}, 0, -8, 3, {{0, 0, 150, 40}, {0, 250, 150, 50}, {140, 0, 10, 300}}, 0, 0},
      {"window_glass", 0, TRIM_GLASS, 300, {0, 24, 140, 252}, 0, 8, 3, {{0, 0, 150, 40}, {0, 250, 150, 50}, {140, 0, 10, 300}}, 0, 0},
      {"offscreen_glass", 1, TRIM_GLASS, 300, {0, 24, 140, 252}, 0, 8, 3, {{0, 0, 150, 40}, {0, 250, 150, 50}, {140, 0, 10, 300}}, 0, 0},
      // (the foot's part runs on under the soft keyboard, 240 pt down)
      {"window_keyboard", 0, 0, 240, {0, 24, 140, 192}, 0, 8, 3, {{0, 0, 150, 40}, {0, 190, 150, 110}, {140, 0, 10, 300}}, 0, 0},
      {"window_keyboard_glass", 0, TRIM_GLASS, 240, {0, 24, 140, 192}, 0, 8, 3, {{0, 0, 150, 40}, {0, 190, 150, 110}, {140, 0, 10, 300}}, 0, 0},
      {"window_over_other", 0, TRIM_OVER, 300, {0, 24, 140, 252}, 0, 8, 3, {{0, 0, 150, 40}, {0, 250, 150, 50}, {140, 0, 10, 300}}, 0, 0},
      {"offscreen_over_other", 1, TRIM_OVER, 300, {0, 24, 140, 252}, 0, 8, 3, {{0, 0, 150, 40}, {0, 250, 150, 50}, {140, 0, 10, 300}}, 0, 0},
      // (sideways: the strips at the left and the right said whole down, the bars across)
      {"window_sideways", 0, 0, 300, {0, 24, 140, 252}, 8, 0, 4, {{0, 0, 20, 300}, {124, 0, 26, 300}, {0, 0, 150, 30}, {0, 270, 150, 30}}, 0, 0},
      {"offscreen_sideways", 1, 0, 300, {0, 24, 140, 252}, -8, 0, 4, {{0, 0, 20, 300}, {124, 0, 26, 300}, {0, 0, 150, 30}, {0, 270, 150, 30}}, 0, 0},
      // (the whole surface scrolls, the parts at the top and the foot across it: no strip around it, the interior
      // moved 16 px up (GL's [16, 600)) cut by the foot's part (500 - 1 px down: GL's [0, 101)) and the top's (to
      // 80 + 1 px: GL's [519, 600)), 300 x (519 - 101) = 125 400 px, one blit)
      {"window_full", 0, TRIM_NO_SIDE, 300, {0, 0, 150, 300}, 0, 8, 2, {{0, 0, 150, 40}, {0, 250, 150, 50}}, 0, 125400},
      {"offscreen_full", 1, TRIM_NO_SIDE, 300, {0, 0, 150, 300}, 0, 8, 2, {{0, 0, 150, 40}, {0, 250, 150, 50}}, 0, 125400},
      // (the fallback's contract kept: a frame drawn whole or with pictures missing never copies, the same as before
      // the copy was trimmed; gl_present_drawn's gates keep these off the copy before take_parts is asked)
      {"window_whole", 0, 0, 300, {0, 24, 140, 252}, 0, 8, 3, {{0, 0, 150, 40}, {0, 250, 150, 50}, {140, 0, 10, 300}}, 1, 0},
      {"offscreen_whole", 1, 0, 300, {0, 24, 140, 252}, 0, 8, 3, {{0, 0, 150, 40}, {0, 250, 150, 50}, {140, 0, 10, 300}}, 1, 0},
      {"window_pictures_missing", 0, 0, 300, {0, 24, 140, 252}, 0, 8, 3, {{0, 0, 150, 40}, {0, 250, 150, 50}, {140, 0, 10, 300}}, 2, 0},
      {"offscreen_pictures_missing", 1, 0, 300, {0, 24, 140, 252}, 0, 8, 3, {{0, 0, 150, 40}, {0, 250, 150, 50}, {140, 0, 10, 300}}, 2, 0},
  };
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) shift_trim_case(&cases[i]);
  shift_trim_quad_case(0);
  shift_trim_quad_case(1);
  shift_trim_no_ui_case(0);
  shift_trim_no_ui_case(1);
  glDeleteFramebuffers(1, &fb);
  glDeleteTextures(1, &tex);
  fb_w = saved_w;
  fb_h = saved_h;
  cur_w = saved_cw;
  cur_h = saved_ch;
  cur_scale = saved_sc;
  offscreen = saved_off;
  gl_parts_whole = saved_pw;
  target_fb = saved_target;
  if (failed == f0) printf("gles_render: shift_trim ok\n");
}

static void glass_topdown_height_invariant_test(void) {
  int f0 = failed;
  int saved_fb_w = fb_w, saved_fb_h = fb_h, saved_offscreen = offscreen, saved_ad_mode = ad_mode;
  double saved_cw = cur_w, saved_ch = cur_h, saved_sc = cur_scale;
  GLuint saved_target = target_fb;

  const double W = 300.0, SC = 2.0;
  const int PW = 600;
  const int heights_px[3] = {1200, 1040, 880};
  GLuint texs[3] = {0, 0, 0}, fbs[3] = {0, 0, 0};
  for (int i = 0; i < 3; i++) {
    glGenTextures(1, &texs[i]);
    glBindTexture(GL_TEXTURE_2D, texs[i]);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, PW, heights_px[i]);
    glGenFramebuffers(1, &fbs[i]);
    epoxy_glBindFramebuffer(GL_FRAMEBUFFER, fbs[i]);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texs[i], 0);
  }

  offscreen = 1;
  ad_mode = 0;
  cur_w = W;
  cur_scale = SC;
  canvas_ok = 0;
  gl_parts_whole = 0;

  // Helper macro to build the <lg::PageShell> + scroll_box scene at a given cur_h.
  // Instance 0: full-height opaque background floor rect (h = cur_h, clip.y1 = cur_h).
  // Instance 1-2: colored content stripes clipped to scroll_box bottom (clip.y1 = cur_h).
  // Instance 3: top floating liquid glass (kind=6, tid=-1).
  float sc[4 * MB_INST];
  #define BUILD_TOP_GLASS_SCENE(CH, FR, FG, FB, C1Y1, C2R, C2G, C2B) do { \
    rect_at(sc + 0 * MB_INST, 0, 0, W, (CH), 0, (FR), (FG), (FB), 0, W, (CH)); \
    rect_at(sc + 1 * MB_INST, 20, 12, 260, 72, 0, 0.15, 0.45, 0.85, 0, W, (C1Y1)); \
    rect_at(sc + 2 * MB_INST, 60, 28, 180, 40, 0, (C2R), (C2G), (C2B), 0, W, (CH)); \
    liquid_at(sc + 3 * MB_INST, 24, 16, 252, 48, 24, -1, W, (CH), 0); \
    sc[3 * MB_INST + 14] = 0.0f; \
  } while (0)

  // (A) Android IME WindowInsetsAnimation shrink: fixed fb_w x fb_h (600x1200), cur_h = 600 -> 560 -> 520 -> 480.
  {
    fb_w = PW;
    fb_h = heights_px[0];
    target_fb = fbs[0];
    current_draw_fb = fbs[0];
    glass_forget();
    cur_h = 600.0;
    BUILD_TOP_GLASS_SCENE(cur_h, 0.95, 0.94, 0.92, cur_h, 0.90, 0.35, 0.20);
    int b0 = blurs_made;
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(sc, 4, 0.95, 0.94, 0.92);
    CHECK(blurs_made == b0 + 1);
    int b_after_warm = blurs_made;

    const double shrink_hs[3] = {560.0, 520.0, 480.0};
    unsigned char *warm_px[3] = {NULL, NULL, NULL};
    size_t nbytes = (size_t)fb_w * (size_t)fb_h * 4;
    for (int k = 0; k < 3; k++) {
      cur_h = shrink_hs[k];
      BUILD_TOP_GLASS_SCENE(cur_h, 0.95, 0.94, 0.92, cur_h, 0.90, 0.35, 0.20);
      mb_host_render_dirty(0, 0, -1, -1);
      gl_present(sc, 4, 0.95, 0.94, 0.92);
      CHECK(blurs_made == b_after_warm);
      warm_px[k] = pixels_of_fb(fbs[0]);
    }
    for (int k = 0; k < 3; k++) {
      cur_h = shrink_hs[k];
      BUILD_TOP_GLASS_SCENE(cur_h, 0.95, 0.94, 0.92, cur_h, 0.90, 0.35, 0.20);
      glass_forget();
      mb_host_render_dirty(0, 0, -1, -1);
      gl_present(sc, 4, 0.95, 0.94, 0.92);
      unsigned char *ref = pixels_of_fb(fbs[0]);
      CHECK(max_pixel_diff(warm_px[k], ref, nbytes) == 0);
      free(ref);
      free(warm_px[k]);
    }
  }

  // (B) Vertical surface resize (fb_h = 1200 -> 1040 -> 880, cur_h = 600 -> 520 -> 440, stretch_h == 0).
  {
    glass_forget();
    fb_w = PW;
    fb_h = heights_px[0];
    target_fb = fbs[0];
    current_draw_fb = fbs[0];
    cur_h = heights_px[0] / SC;
    BUILD_TOP_GLASS_SCENE(cur_h, 0.95, 0.94, 0.92, cur_h, 0.90, 0.35, 0.20);
    int b0 = blurs_made;
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(sc, 4, 0.95, 0.94, 0.92);
    CHECK(blurs_made == b0 + 1);
    int b_after_warm = blurs_made;

    unsigned char *warm_px[2] = {NULL, NULL};
    for (int k = 1; k <= 2; k++) {
      fb_h = heights_px[k];
      target_fb = fbs[k];
      current_draw_fb = fbs[k];
      cur_h = heights_px[k] / SC;
      BUILD_TOP_GLASS_SCENE(cur_h, 0.95, 0.94, 0.92, cur_h, 0.90, 0.35, 0.20);
      mb_host_render_dirty(0, 0, -1, -1);
      gl_present(sc, 4, 0.95, 0.94, 0.92);
      CHECK(blurs_made == b_after_warm);
      warm_px[k - 1] = pixels_of_fb(fbs[k]);
    }
    for (int k = 1; k <= 2; k++) {
      fb_h = heights_px[k];
      target_fb = fbs[k];
      current_draw_fb = fbs[k];
      cur_h = heights_px[k] / SC;
      BUILD_TOP_GLASS_SCENE(cur_h, 0.95, 0.94, 0.92, cur_h, 0.90, 0.35, 0.20);
      glass_forget();
      mb_host_render_dirty(0, 0, -1, -1);
      gl_present(sc, 4, 0.95, 0.94, 0.92);
      unsigned char *ref = pixels_of_fb(fbs[k]);
      CHECK(max_pixel_diff(warm_px[k - 1], ref, (size_t)fb_w * (size_t)fb_h * 4) == 0);
      free(ref);
      free(warm_px[k - 1]);
    }
  }

  // (C) Negative cases on fixed 600x1200 FBO: must miss & recapture with 0 pixel diff vs cold reference.
  fb_w = PW;
  fb_h = heights_px[0];
  target_fb = fbs[0];
  current_draw_fb = fbs[0];
  size_t nbytes0 = (size_t)fb_w * (size_t)fb_h * 4;

  // (C1) Glass near bottom gets clipped by new cur_h (m->h shrinks) -> must miss.
  {
    glass_forget();
    cur_h = 600.0;
    rect_at(sc + 0 * MB_INST, 0, 0, W, cur_h, 0, 0.95, 0.94, 0.92, 0, W, cur_h);
    rect_at(sc + 1 * MB_INST, 20, 220, 260, 90, 0, 0.20, 0.55, 0.85, 0, W, cur_h);
    liquid_at(sc + 2 * MB_INST, 24, 240, 252, 48, 24, -1, W, cur_h, 0);
    sc[2 * MB_INST + 14] = 0.0f;
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(sc, 3, 0.95, 0.94, 0.92);
    int b_warm = blurs_made;

    cur_h = 270.0;
    rect_at(sc + 0 * MB_INST, 0, 0, W, cur_h, 0, 0.95, 0.94, 0.92, 0, W, cur_h);
    rect_at(sc + 1 * MB_INST, 20, 220, 260, 90, 0, 0.20, 0.55, 0.85, 0, W, cur_h);
    liquid_at(sc + 2 * MB_INST, 24, 240, 252, 48, 24, -1, W, cur_h, 0);
    sc[2 * MB_INST + 14] = 0.0f;
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(sc, 3, 0.95, 0.94, 0.92);
    CHECK(blurs_made == b_warm + 1);
    unsigned char *got = pixels_of_fb(fbs[0]);
    glass_forget();
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(sc, 3, 0.95, 0.94, 0.92);
    unsigned char *ref = pixels_of_fb(fbs[0]);
    CHECK(max_pixel_diff(got, ref, nbytes0) == 0);
    free(got);
    free(ref);
  }

  // (C2) Content clip bottom b[19] enters top glass dep -> must miss.
  {
    glass_forget();
    cur_h = 600.0;
    BUILD_TOP_GLASS_SCENE(cur_h, 0.95, 0.94, 0.92, cur_h, 0.90, 0.35, 0.20);
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(sc, 4, 0.95, 0.94, 0.92);
    int b_warm = blurs_made;

    cur_h = 560.0;
    BUILD_TOP_GLASS_SCENE(cur_h, 0.95, 0.94, 0.92, 40.0, 0.90, 0.35, 0.20);
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(sc, 4, 0.95, 0.94, 0.92);
    CHECK(blurs_made == b_warm + 1);
    unsigned char *got = pixels_of_fb(fbs[0]);
    glass_forget();
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(sc, 4, 0.95, 0.94, 0.92);
    unsigned char *ref = pixels_of_fb(fbs[0]);
    CHECK(max_pixel_diff(got, ref, nbytes0) == 0);
    free(got);
    free(ref);
  }

  // (C3) Opaque floor color changes while cur_h shrinks -> must miss.
  {
    glass_forget();
    cur_h = 600.0;
    BUILD_TOP_GLASS_SCENE(cur_h, 0.95, 0.94, 0.92, cur_h, 0.90, 0.35, 0.20);
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(sc, 4, 0.95, 0.94, 0.92);
    int b_warm = blurs_made;

    cur_h = 560.0;
    BUILD_TOP_GLASS_SCENE(cur_h, 0.20, 0.80, 0.30, cur_h, 0.90, 0.35, 0.20);
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(sc, 4, 0.95, 0.94, 0.92);
    CHECK(blurs_made == b_warm + 1);
    unsigned char *got = pixels_of_fb(fbs[0]);
    glass_forget();
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(sc, 4, 0.95, 0.94, 0.92);
    unsigned char *ref = pixels_of_fb(fbs[0]);
    CHECK(max_pixel_diff(got, ref, nbytes0) == 0);
    free(got);
    free(ref);
  }

  // (C4) Content under glass changes, and clear-color red channel key[3]=r changes -> both must miss.
  {
    glass_forget();
    cur_h = 600.0;
    BUILD_TOP_GLASS_SCENE(cur_h, 0.95, 0.94, 0.92, cur_h, 0.90, 0.35, 0.20);
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(sc, 4, 0.95, 0.94, 0.92);
    int b_warm = blurs_made;

    cur_h = 560.0;
    BUILD_TOP_GLASS_SCENE(cur_h, 0.95, 0.94, 0.92, cur_h, 0.10, 0.90, 0.40);
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(sc, 4, 0.95, 0.94, 0.92);
    CHECK(blurs_made == b_warm + 1);
    unsigned char *got = pixels_of_fb(fbs[0]);
    glass_forget();
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(sc, 4, 0.95, 0.94, 0.92);
    unsigned char *ref = pixels_of_fb(fbs[0]);
    CHECK(max_pixel_diff(got, ref, nbytes0) == 0);
    free(got);
    free(ref);

    // Clear color red channel (key[3] = r) must remain strictly checked when no opaque floor covers the glass.
    glass_forget();
    cur_h = 600.0;
    liquid_at(sc + 0 * MB_INST, 24, 16, 252, 48, 24, -1, W, cur_h, 0);
    sc[0 * MB_INST + 14] = 0.0f;
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(sc, 1, 0.10, 0.40, 0.70);
    b_warm = blurs_made;
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(sc, 1, 0.90, 0.40, 0.70);
    CHECK(blurs_made == b_warm + 1);
    got = pixels_of_fb(fbs[0]);
    glass_forget();
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(sc, 1, 0.90, 0.40, 0.70);
    ref = pixels_of_fb(fbs[0]);
    CHECK(max_pixel_diff(got, ref, nbytes0) == 0);
    free(got);
    free(ref);
  }

  #undef BUILD_TOP_GLASS_SCENE

  glass_free();
  for (int i = 0; i < 3; i++) {
    glDeleteFramebuffers(1, &fbs[i]);
    glDeleteTextures(1, &texs[i]);
  }
  fb_w = saved_fb_w;
  fb_h = saved_fb_h;
  cur_w = saved_cw;
  cur_h = saved_ch;
  cur_scale = saved_sc;
  offscreen = saved_offscreen;
  ad_mode = saved_ad_mode;
  target_fb = saved_target;
  current_draw_fb = saved_target;
  epoxy_glBindFramebuffer(GL_FRAMEBUFFER, saved_target);
  CHECK(glGetError() == GL_NO_ERROR);
  if (failed == f0) printf("gles_render: glass_topdown_height_invariant ok\n");
}

// plain_predicates: is_simple_rect says 0 of an instance with a NaN, an infinity or a kind past int's range anywhere
// it reads, never relying on a comparison a NaN passes or on (int) of such a float; mb_kind_is rounds as the vertex
// shader does; chain_plan on a tiny frame (at most MB_TINY_FRAME_PIECES pieces) plans its lookahead chain once the rect
// and strip programs are made, glyphs or not, and never without the rect program.
static float *pp_glyph(float *d, double x, double y, double w, double h, double W, double H) {
  rect_at(d, x, y, w, h, 1, 0.1, 0.1, 0.1, 0, W, H);
  d[11] = 1.0f;
  d[12] = 16.0f;
  d[13] = 128.0f;
  d[14] = 16.0f;
  d[15] = 16.0f;
  return d;
}

static void pp_non_finite(void) {
  const float bad[3] = {NAN, INFINITY, -INFINITY};
  static float r[MB_INST], q[MB_INST];
  // a rect inside a rounded clip (60..63, radii 24..27, squircle 28..31) and a second (40..43, 44..47, 48..51), clear
  // of both's corners: plain
  rect_at(r, 80, 62, 10, 10, 0, 0.1, 0.1, 0.1, 0, 200, 300);
  r[16] = 49.0f; r[17] = 39.0f; r[18] = 131.0f; r[19] = 101.0f;
  r[60] = 60.0f; r[61] = 50.0f; r[62] = 120.0f; r[63] = 90.0f;
  r[24] = r[25] = r[26] = r[27] = 10.0f;
  r[28] = r[29] = r[30] = r[31] = 0.6f;
  r[40] = 50.0f; r[41] = 40.0f; r[42] = 130.0f; r[43] = 100.0f;
  r[44] = r[45] = r[46] = r[47] = 6.0f;
  r[48] = r[49] = r[50] = r[51] = 0.6f;
  CHECK(is_simple_rect(r, 0) == 1);
  // (each slot read: the box, the kind, both clips' rects, radii and squircles)
  const int slots[] = {0, 1, 2, 3, 5, 24, 25, 26, 27, 28, 29, 30, 31, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51,
                       60, 61, 62, 63};
  int cases = 0, wrong = 0;
  for (size_t si = 0; si < sizeof slots / sizeof slots[0]; si++) {
    for (int bi = 0; bi < 3; bi++) {
      memcpy(q, r, sizeof q);
      q[slots[si]] = bad[bi];
      // (a radius of +infinity: the corner's reach past everything, not clear either)
      cases++;
      if (is_simple_rect(q, 0) != 0) {
        wrong++;
        printf("gles_render: plain_predicates non-finite: rect slot %d = %g said plain\n", slots[si], (double)bad[bi]);
      }
    }
  }
  // (a radius NaN, the others 0: past the all-square shortcut, still not clear)
  for (int k = 0; k < 4; k++) {
    memcpy(q, r, sizeof q);
    q[24] = q[25] = q[26] = q[27] = 0.0f;
    q[24 + k] = NAN;
    cases++;
    wrong += is_simple_rect(q, 0) != 0;
  }
  // (the kind past int's range, either way)
  const float big[4] = {1e20f, -1e20f, 3.0e9f, -3.0e9f};
  for (int k = 0; k < 4; k++) {
    memcpy(q, r, sizeof q);
    q[5] = big[k];
    cases++;
    wrong += is_simple_rect(q, 0) != 0;
  }
  // (no rounded clip at all: a NaN box still not plain)
  for (int k = 0; k < 4; k++) {
    memcpy(q, r, sizeof q);
    for (int j = 24; j < 32; j++) q[j] = 0.0f;
    for (int j = 40; j < 52; j++) q[j] = 0.0f;
    for (int j = 60; j < 64; j++) q[j] = 0.0f;
    CHECK(is_simple_rect(q, 0) == 1);
    q[k] = NAN;
    cases++;
    wrong += is_simple_rect(q, 0) != 0;
  }
  // (the kind's rounding kept where it is finite: 0.49 a rect's, 0.5 not)
  memcpy(q, r, sizeof q);
  q[5] = 0.49f;
  CHECK(is_simple_rect(q, 0) == 1);
  q[5] = 0.5f;
  CHECK(is_simple_rect(q, 0) == 0);
  // (and where the single precision sum rounds as (int)(b[5] + 0.5f) and the vertex shader find it: the float before
  // 0.5f a glyph (its sum rounds to 1.0f), the float before 1.5f a glyph still (its sum 0x1.fffffep+0f exact, below
  // 2), -1.0f a rect (-0.5f truncated to 0), -1.5f neither (-1.0f))
  const float edge[4] = {0x1.fffffep-2f, 0x1.7ffffep+0f, -1.0f, -1.5f};
  const int edge_rect[4] = {0, 0, 1, 0}, edge_glyph[4] = {1, 1, 0, 0};
  for (int k = 0; k < 4; k++) {
    memcpy(q, r, sizeof q);
    q[5] = edge[k];
    int as_rect = is_simple_rect(q, 0);
    if (as_rect != edge_rect[k]) printf("gles_render: plain_predicates kind %a: rect %d\n", (double)edge[k], as_rect);
    CHECK(as_rect == edge_rect[k]);
    CHECK(mb_kind_is(edge[k], 0) == edge_rect[k] && mb_kind_is(edge[k], 1) == edge_glyph[k]);
    CHECK(((int)(edge[k] + 0.5f) == 0) == edge_rect[k] && ((int)(edge[k] + 0.5f) == 1) == edge_glyph[k]);
    cases++;
  }
  // (mb_kind_is the same as (int)(k + 0.5f) == kind for every float within 64 ulps of each half (-1.5 .. 19.5) and of
  // each whole kind, kinds 0 .. 20 asked)
  {
    int sweep = 0, differ = 0;
    for (int h = -3; h <= 40; h++) {
      float at = (float)h * 0.5f;
      uint32_t u;
      memcpy(&u, &at, sizeof u);
      for (int d = -64; d <= 64; d++) {
        uint32_t v = (uint32_t)((int64_t)u + d);
        float k5;
        memcpy(&k5, &v, sizeof k5);
        if (!isfinite(k5)) continue;
        for (int kind = 0; kind <= 20; kind++) {
          sweep++;
          if (mb_kind_is(k5, kind) != ((int)(k5 + 0.5f) == kind)) differ++;
        }
      }
    }
    CHECK(sweep > 50000 && differ == 0);
    printf("gles_render: plain_predicates kind rounding: %d (value, kind) pairs by the half and whole floats, %d differ\n",
           sweep, differ);
  }
  CHECK(wrong == 0);
  printf("gles_render: plain_predicates non-finite: %d cases, %d said plain\n", cases, wrong);
}

// (a tiny frame's lookahead chain: chain_plan with the rect and strip programs made plans a run of rects, and of rects
// and glyphs; without the rect program it plans none)
static void pp_tiny_chain(void) {
  CHECK(prog_rect_ready(1) && prog_rect != 0);
  ensure_prog_flat();
  CHECK(prog_flat != 0);
  double ks = cur_scale;
  cur_scale = 2.0;
  const double W = 200.0, H = 300.0;
  static float t[8 * MB_INST];
  const float box[4] = {0.0f, 0.0f, (float)W, (float)H};
  static gl_chain_draw c;
  // (0) rects alone: planned
  int n = 0;
  rect_at(t + n++ * MB_INST, 0, 0, W, H, 0, 0.97, 0.96, 0.95, 0, W, H);
  rect_at(t + n++ * MB_INST, 10, 10, 40, 20, 0, 0.2, 0.3, 0.9, 0, W, H);
  CHECK(n <= MB_TINY_FRAME_PIECES && is_simple_rect(t, 0) && is_simple_rect(t, 1));
  int rects = chain_plan(t, 0, n, n, n, box, NULL, 0, NULL, NULL, 0, &c);
  CHECK(rects > 0);
  // (1) and glyphs, one with a gradient: planned
  float *gg = pp_glyph(t + n++ * MB_INST, 20, 40, 12, 12, W, H);
  gg[4] = 1.0f;
  for (int k = 0; k < 2; k++) pp_glyph(t + n++ * MB_INST, 40 + k * 10, 60, 8, 8, W, H);
  CHECK(n <= MB_TINY_FRAME_PIECES);
  int glyphs = chain_plan(t, 0, n, n, n, box, NULL, 0, NULL, NULL, 0, &c);
  CHECK(glyphs > 0);
  // (2) the rect program not made: never planned
  GLuint kept_rect = prog_rect;
  prog_rect = 0;
  prog_failed[MB_SLOT_RECT] = 1;  // (not taken from ahead or compiled here)
  int no_rect = chain_plan(t, 0, 2, 2, 2, box, NULL, 0, NULL, NULL, 0, &c);
  prog_failed[MB_SLOT_RECT] = 0;
  prog_rect = kept_rect;
  CHECK(no_rect == -1);
  printf("gles_render: plain_predicates tiny chain: rects %d, with glyphs %d, no rect program %d\n", rects, glyphs,
         no_rect);
  cur_scale = ks;
}

static void plain_predicates_test(void) {
  int f0 = failed;
  pp_non_finite();
  gl_set_prog_cache_dir(NULL);
  gl_setup();
  pp_tiny_chain();
  glass_forget();
  canvas_lost();
  CHECK(glGetError() == GL_NO_ERROR);
  if (failed == f0) printf("gles_render: plain_predicates ok\n");
}

// Every program the renderer draws with links, and asks for no more vertex attributes than GLES 3.0 / WebGL2 promise
// (GL_MAX_VERTEX_ATTRIBS 16, gl_VertexID and gl_InstanceID counted against it by some drivers): held to half of
// that, each attribute below location 14; the main programs to the quad's one, their instances fetched from inst_tex.
static void vertex_attrib_budget_test(GLuint fb) {
  int f0 = failed;
  for (int g = 0; g < MB_PROGS; g++)
    if (!progs[g].p) progs[g] = make_prog(g);
  ensure_prog_flat();
  ensure_prog_rect_impl(0);
  ensure_post_impl(0);
  ensure_ad_prog();
  ensure_ad_peak_prog();
  ensure_veil_prog();
  GLint most = 0;
  epoxy_glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &most);
  CHECK(most >= 16);
  int mains = 0;
  for (int slot = 0; slot < MB_SLOTS; slot++) {
    char fs_head[MB_FS_HEAD];
    prog_src src = prog_src_of(slot, fs_head, sizeof fs_head);
    GLuint p = slot < MB_PROGS ? progs[slot].p
               : slot == MB_SLOT_FLAT ? prog_flat
               : slot == MB_SLOT_RECT ? prog_rect
               : slot == MB_SLOT_POST ? post
               : slot == MB_SLOT_ADAPTIVE ? ad_prog
               : slot == MB_SLOT_AD_PEAK ? ad_peak_prog
               : slot == MB_SLOT_VEIL ? veil_prog : 0;
    GLint linked = 0, listed = 0;
    if (p) glGetProgramiv(p, GL_LINK_STATUS, &linked);
    CHECK(p != 0 && linked == GL_TRUE);
    if (!p || linked != GL_TRUE) {
      fprintf(stderr, "gles_render_test: program %s not linked\n", src.tag);
      continue;
    }
    glGetProgramiv(p, GL_ACTIVE_ATTRIBUTES, &listed);
    int active = 0, max_loc = -1;
    for (GLint i = 0; i < listed; i++) {
      char name[64];
      GLint size = 0;
      GLenum type = 0;
      glGetActiveAttrib(p, (GLuint)i, sizeof name, NULL, &size, &type, name);
      if (strncmp(name, "gl_", 3) == 0) continue;
      active++;
      GLint loc = glGetAttribLocation(p, name);
      if (loc > max_loc) max_loc = loc;
    }
    int vid = strstr(src.vs_body, "gl_VertexID") != NULL;
    int iid = strstr(src.vs_body, "gl_InstanceID") != NULL;
    int total = active + vid + iid;
    if (src.vs_body == VS) {
      mains++;
      CHECK(active == 1 && max_loc == 0 && !vid);
    }
    CHECK(total <= 16 && total <= 8 && max_loc < 14);
    printf("gles_render: attribs %s active=%d vertex_id=%d instance_id=%d total=%d max_loc=%d\n", src.tag, active,
           vid, iid, total, max_loc);
  }
  CHECK(mains == MB_PROGS + 2);
  gl_use(0);
  prog_now = 0;
  prog_cur = NULL;
  // the instances' texture not made (out of memory): nothing drawn from texels never written, the failure told without
  // a glGetError, made again by the next frame
  {
    float one[MB_INST];
    memset(one, 0, sizeof one);
    one[2] = 64.0f; one[3] = 64.0f;
    one[8] = 0.2f; one[9] = 0.6f; one[10] = 0.9f; one[11] = 1.0f;
    one[16] = -1e9f; one[17] = -1e9f; one[18] = 1e9f; one[19] = 1e9f;
    GLuint was_fb = target_fb;
    int was_w = fb_w, was_h = fb_h;
    double was_cw = cur_w, was_ch = cur_h, was_sc = cur_scale;
    target_fb = fb;
    fb_w = 300;
    fb_h = 600;
    cur_w = 150.0;
    cur_h = 300.0;
    cur_scale = 2.0;
    mb_render_trim();
    gl_present(one, 1, 0.0, 0.0, 0.0);
    (void)mb_render_take_gpu_error();
    mb_render_trim();
    int err0 = gl_error_checks;
    // (the frame kept drawn again: draw_into, which writes the instances first)
    sim_inst_storage_fail = 1;
    draw_kept();
    sim_inst_storage_fail = 0;
    CHECK(inst_tex == 0 && inst_tex_rows == 0);
    // (its failure's path alone reads GL's errors, and leaves none queued)
    CHECK(gl_error_checks > err0);
    CHECK(mb_render_take_gpu_error() & 1);
    CHECK(epoxy_glGetError() == GL_NO_ERROR);
    // (made healthy, cold: no glGetError)
    err0 = gl_error_checks;
    draw_kept();
    CHECK(gl_error_checks == err0);
    if (!inst_tex) printf("gles_render_test: inst_oom kept_count=%d encode_missing=%d fb=%u\n", kept_count, encode_missing, fb);
    CHECK(inst_tex != 0 && inst_tex_rows >= 1);
    CHECK(mb_render_take_gpu_error() == 0);
    CHECK(epoxy_glGetError() == GL_NO_ERROR);

    // gles_pixels_of must fail closed on hard inst_upload OOM without modifying `out` or leaking GL bindings,
    // and must succeed cleanly on a subsequent same-size retry once the failure clears.
    {
      const int pw = 16, ph = 16;
      const size_t nbytes = (size_t)pw * (size_t)ph * 4u;
      uint8_t out_px[16 * 16 * 4];
      memset(out_px, 0xA5, nbytes);
      mb_render_trim();
      GLint saved_draw = 0, saved_read = 0, saved_pack = 0;
      glPixelStorei(GL_PACK_ALIGNMENT, 2);
      glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &saved_draw);
      glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &saved_read);
      glGetIntegerv(GL_PACK_ALIGNMENT, &saved_pack);
      sim_inst_storage_fail = 1;
      int32_t ok_fail = gles_pixels_of(one, 1, 0.2, 0.4, 0.6, 1.0, pw, ph, out_px);
      sim_inst_storage_fail = 0;
      CHECK(ok_fail == 0);
      int untouched = 1;
      for (size_t i = 0; i < nbytes; i++) {
        if (out_px[i] != 0xA5) {
          untouched = 0;
          break;
        }
      }
      CHECK(untouched);
      GLint after_draw = 0, after_read = 0, after_pack = 0;
      glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &after_draw);
      glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &after_read);
      glGetIntegerv(GL_PACK_ALIGNMENT, &after_pack);
      CHECK(after_draw == saved_draw && after_read == saved_read && after_pack == saved_pack);
      (void)mb_render_take_gpu_error();
      int32_t ok_retry = gles_pixels_of(one, 1, 0.2, 0.4, 0.6, 1.0, pw, ph, out_px);
      CHECK(ok_retry == 1);
      CHECK(abs((int)out_px[0] - 51) <= 3 && abs((int)out_px[1] - 153) <= 3 &&
            abs((int)out_px[2] - 230) <= 3 && out_px[3] == 255);
      glPixelStorei(GL_PACK_ALIGNMENT, 4);
      CHECK(mb_render_take_gpu_error() == 0);
      CHECK(epoxy_glGetError() == GL_NO_ERROR);
    }

    // Same fail-closed contract when the main inst_tex_ring slots are already warm and only the blur-layer
    // composite texture (`bl_comp_ring`) allocation fails inside `draw_comp`.
    {
      const int lw = 120, lh = 64;
      const size_t lbytes = (size_t)lw * (size_t)lh * 4u;
      uint8_t *lout = (uint8_t *)malloc(lbytes);
      CHECK(lout != NULL);
      if (lout) {
        mb_render_trim();
        for (int i = 0; i < MB_INST_RING; i++) {
          CHECK(gles_pixels_of(one, 1, 0.2, 0.4, 0.6, 1.0, 16, 16, lout) == 1);
        }
        float lsc[5 * MB_INST];
        memset(lsc, 0, sizeof lsc);
        layer_scene(lsc, lw, lh);
        memset(lout, 0xA5, lbytes);
        sim_inst_storage_fail = 1;
        int32_t ok_comp_fail = gles_pixels_of(lsc, 5, 0.2, 0.4, 0.6, 1.0, lw, lh, lout);
        sim_inst_storage_fail = 0;
        CHECK(ok_comp_fail == 0);
        int comp_untouched = 1;
        for (size_t i = 0; i < lbytes; i++) {
          if (lout[i] != 0xA5) {
            comp_untouched = 0;
            break;
          }
        }
        CHECK(comp_untouched);
        (void)mb_render_take_gpu_error();
        int32_t ok_comp_retry = gles_pixels_of(lsc, 5, 0.2, 0.4, 0.6, 1.0, lw, lh, lout);
        CHECK(ok_comp_retry == 1);
        size_t bg_off = (size_t)(lh - 2) * (size_t)lw * 4u + 8u;
        CHECK(lout[bg_off + 3] == 255 && (lout[bg_off] != 0xA5 || lout[bg_off + 1] != 0xA5 || lout[bg_off + 2] != 0xA5));
        // Confirm the blur layer itself composited back (green child inside the (10,10,40,40) layer, not only ground).
        size_t layer_off = (size_t)25 * (size_t)lw * 4u + (size_t)25 * 4u;
        CHECK(lout[layer_off + 3] == 255 && lout[layer_off + 1] > lout[layer_off] && lout[layer_off + 1] > lout[layer_off + 2]);
        free(lout);
      }
      CHECK(mb_render_take_gpu_error() == 0);
      CHECK(epoxy_glGetError() == GL_NO_ERROR);
    }

    // Offscreen frosted glass with `blur_post_fail` must never cache the unfiltered fallback into a glass slot:
    // two consecutive readbacks must both return 0 leaving `out` untouched, and the first readback after clearing
    // `blur_post_fail` must succeed with zero pixel difference from the clean baseline.
    {
      const int gw = 120, gh = 80;
      const size_t gbytes = (size_t)gw * (size_t)gh * 4u;
      uint8_t *base_px = (uint8_t *)malloc(gbytes);
      uint8_t *gout = (uint8_t *)malloc(gbytes);
      CHECK(base_px != NULL && gout != NULL);
      if (base_px && gout) {
        float gsc[4 * MB_INST];
        memset(gsc, 0, sizeof gsc);
        rect_at(gsc + 0 * MB_INST, 0, 0, 40, gh, 0, 0.90, 0.25, 0.20, 0, gw, gh);
        rect_at(gsc + 1 * MB_INST, 40, 0, 40, gh, 0, 0.20, 0.80, 0.30, 0, gw, gh);
        rect_at(gsc + 2 * MB_INST, 80, 0, 40, gh, 0, 0.20, 0.35, 0.90, 0, gw, gh);
        float *gd = gsc + 3 * MB_INST;
        rect_at(gd, 16, 12, 88, 56, 5, 0.96, 0.96, 0.94, -1, gw, gh);
        gd[6] = 1.0f; gd[7] = 8.5f; gd[11] = 0.96f; gd[15] = 1.0f; gd[22] = -1.0f; gd[54] = 56.0f; gd[55] = 40.0f;
        slots_invalidate();
        CHECK(gles_pixels_of(gsc, 4, 0.98, 0.98, 0.99, 1.0, gw, gh, base_px) == 1);
        slots_invalidate();
        blur_post_fail = 1;
        for (int attempt = 0; attempt < 2; attempt++) {
          memset(gout, 0xA5, gbytes);
          CHECK(gles_pixels_of(gsc, 4, 0.98, 0.98, 0.99, 1.0, gw, gh, gout) == 0);
          int untouched = 1;
          for (size_t i = 0; i < gbytes; i++) {
            if (gout[i] != 0xA5) {
              untouched = 0;
              break;
            }
          }
          CHECK(untouched);
        }
        blur_post_fail = 0;
        gl_glass_failed = 0;
        (void)mb_render_take_gpu_error();
        // Direct reuse before invalidating slots still hits the `raw == 1` unfiltered slot and must stay failed.
        memset(gout, 0xA5, gbytes);
        CHECK(gles_pixels_of(gsc, 4, 0.98, 0.98, 0.99, 1.0, gw, gh, gout) == 0);
        int still_untouched = 1;
        for (size_t i = 0; i < gbytes; i++) {
          if (gout[i] != 0xA5) {
            still_untouched = 0;
            break;
          }
        }
        CHECK(still_untouched);
        // After invalidating slots (e.g. init_offscreen / fresh capture), readback must match the clean baseline.
        slots_invalidate();
        memset(gout, 0xA5, gbytes);
        CHECK(gles_pixels_of(gsc, 4, 0.98, 0.98, 0.99, 1.0, gw, gh, gout) == 1);
        CHECK(memcmp(gout, base_px, gbytes) == 0);
      }
      free(base_px);
      free(gout);
      CHECK(mb_render_take_gpu_error() == 0);
      CHECK(epoxy_glGetError() == GL_NO_ERROR);
    }

    // a native view's picture of a part of its content (a tall page's, view_parts_in): its c2 made that part as drawn,
    // in the instances' texture; where the part is outside the picture, nothing drawn. The view a 64 x 64 point rect
    // over a ground: drawn whole, then holding the content's lower half (top 0.5, height 0.5): its upper half not drawn.
    {
      static const uint8_t pic[8] = {230, 40, 30, 255, 30, 60, 220, 255};
      glGenTextures(1, &test_view_tex);
      glBindTexture(GL_TEXTURE_2D, test_view_tex);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, pic);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      test_view_tid = MB_VIEW_TEX + 5;
      float sc[2 * MB_INST];
      rect_at(sc, 0, 0, 150, 300, 0, 0.0, 0.0, 0.0, 0, 150.0, 300.0);
      rect_at(sc + MB_INST, 10, 10, 64, 64, 9, 1.0, 1.0, 1.0, test_view_tid, 150.0, 300.0);
      sc[MB_INST + 12] = 0.0f; sc[MB_INST + 13] = 0.0f; sc[MB_INST + 14] = 1.0f; sc[MB_INST + 15] = 1.0f;
      float kept[2 * MB_INST];
      memcpy(kept, sc, sizeof sc);
      int drawn[2] = {0, 0};
      for (int pass = 0; pass < 2; pass++) {
        test_view_top = pass ? 0.5f : 0.0f;
        test_view_height = pass ? 0.5f : 1.0f;
        gl_present(sc, 2, 0.0, 0.0, 0.0);
        draw_kept();
        unsigned char *px = pixels_of_fb(fb);
        // (the view's pixels, 20..148 across and down at scale 2, a margin in from its edges)
        for (int y = 24; y < 144; y++)
          for (int x = 24; x < 144; x++) {
            const unsigned char *q = px + ((size_t)(fb_h - 1 - y) * fb_w + x) * 4;
            if (q[0] + q[2] > 120) drawn[pass]++;
          }
        free(px);
      }
      printf("gles_render: view_parts drawn whole=%d lower_half=%d\n", drawn[0], drawn[1]);
      CHECK(drawn[0] == 120 * 120);
      CHECK(drawn[1] > 120 * 120 * 4 / 10 && drawn[1] < 120 * 120 * 6 / 10);
      // (the frame's own instances untouched: only what was drawn changed)
      CHECK(memcmp(fbuf, kept, sizeof kept) == 0);
      CHECK(epoxy_glGetError() == GL_NO_ERROR && feedback_loops == 0);
      test_view_tid = 0;
      test_view_top = 0.0f;
      test_view_height = 1.0f;
      glDeleteTextures(1, &test_view_tex);
      test_view_tex = 0;
    }
    // a native view's picture cut to its corners as a box of its rect and radius is (mb_sd_box: smooth for a positive
    // radius, circular for a negative one), at a fractional place: a white picture over a black ground covers each
    // pixel as a white kind 0 box of the same rect and corners does, its corner's curve crossing pixels partly covered;
    // a box drawn after it the colour it is (the state after the hole as before)
    {
      static const uint8_t white[4] = {255, 255, 255, 255};
      glGenTextures(1, &test_view_tex);
      glBindTexture(GL_TEXTURE_2D, test_view_tex);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      test_view_tid = MB_VIEW_TEX + 6;
      for (int circ = 0; circ < 2; circ++) {
        float r = circ ? -20.0f : 20.0f;
        unsigned char *px[2] = {NULL, NULL};
        for (int k = 0; k < 2; k++) {
          float sc[3 * MB_INST];
          rect_at(sc, 0, 0, 150, 300, 0, 0.0, 0.0, 0.0, 0, 150.0, 300.0);
          rect_at(sc + MB_INST, 10.3, 10.6, 100, 80, k == 0 ? 9 : 0, 1.0, 1.0, 1.0, k == 0 ? test_view_tid : 0, 150.0,
                  300.0);
          sc[MB_INST + 4] = r;
          sc[MB_INST + 36] = sc[MB_INST + 37] = sc[MB_INST + 38] = sc[MB_INST + 39] = r;
          sc[MB_INST + 12] = 0.0f; sc[MB_INST + 13] = 0.0f; sc[MB_INST + 14] = 1.0f; sc[MB_INST + 15] = 1.0f;
          rect_at(sc + 2 * MB_INST, 20, 200, 40, 40, 0, 0.8, 0.2, 0.1, 0, 150.0, 300.0);
          gl_present(sc, 3, 0.0, 0.0, 0.0);
          draw_kept();
          px[k] = pixels_of_fb(fb);
        }
        int partial = 0, worst = 0;
        for (int y = 0; y < fb_h; y++)
          for (int x = 0; x < fb_w; x++) {
            const unsigned char *a = px[0] + ((size_t)y * fb_w + x) * 4, *b = px[1] + ((size_t)y * fb_w + x) * 4;
            int d = abs((int)a[0] - (int)b[0]);
            if (d > worst) worst = d;
            // (the top left corner, top down: its square 20pt * 1.25 at 2x from 20.6, 21.2, its edges' own pixels out)
            int yt = fb_h - 1 - y;
            if (x >= 22 && x < 72 && yt >= 23 && yt < 73 && a[0] > 0 && a[0] < 255) partial++;
          }
        const unsigned char *mid = px[0] + ((size_t)(fb_h - 1 - 100) * fb_w + 120) * 4;
        const unsigned char *box = px[0] + ((size_t)(fb_h - 1 - 440) * fb_w + 80) * 4;
        printf("gles_render: view hole corner (%s) %d partly covered pixels in its corner, at most %d/255 off a box's, "
               "middle %d, box after (%d,%d,%d)\n", circ ? "circular" : "smooth", partial, worst, mid[0], box[0], box[1],
               box[2]);
        CHECK(partial >= 30);
        CHECK(worst <= 2);
        CHECK(mid[0] == 255);
        CHECK(abs((int)box[0] - 204) <= 1 && abs((int)box[1] - 51) <= 1 && abs((int)box[2] - 26) <= 1 && box[3] == 255);
        free(px[0]);
        free(px[1]);
      }
      // (a view seen in part, slot 11: a white picture at 0.5 over a black ground is half white; each step of its fade
      // drawn again in the view's part alone the bytes of a cold whole frame)
      for (int i = 0; i < 5; i++) {
        const float al = 1.0f - 0.25f * i;
        float sc[3 * MB_INST];
        rect_at(sc, 0, 0, 150, 300, 0, 0.0, 0.0, 0.0, 0, 150.0, 300.0);
        rect_at(sc + MB_INST, 10, 10, 100, 80, 9, 1.0, 1.0, 1.0, test_view_tid, 150.0, 300.0);
        sc[MB_INST + 11] = al;
        sc[MB_INST + 4] = sc[MB_INST + 36] = sc[MB_INST + 37] = sc[MB_INST + 38] = sc[MB_INST + 39] = 20.0f;
        sc[MB_INST + 14] = 1.0f; sc[MB_INST + 15] = 1.0f;
        rect_at(sc + 2 * MB_INST, 20, 70, 20, 10, 0, 0.8, 0.2, 0.1, 0, 150.0, 300.0);
        if (i) gl_dirty_add(10, 10, 100, 80);
        gl_present(sc, 3, 0.0, 0.0, 0.0);
        draw_kept();
        unsigned char *px = pixels_of_fb(fb);
        glass_forget();
        gl_present(sc, 3, 0.0, 0.0, 0.0);
        draw_kept();
        unsigned char *cold = pixels_of_fb(fb);
        const unsigned char *mid = px + ((size_t)(fb_h - 1 - 100) * fb_w + 120) * 4;
        const unsigned char *over = px + ((size_t)(fb_h - 1 - 150) * fb_w + 60) * 4;
        int want = (int)lroundf(255.0f * al);
        printf("gles_render: view at %.2f over black: %d,%d,%d (expected %d)\n", al, mid[0], mid[1], mid[2], want);
        for (int c = 0; c < 3; c++) CHECK(abs((int)mid[c] - want) <= 1);
        CHECK(abs((int)over[0] - 204) <= 1 && abs((int)over[1] - 51) <= 1 && abs((int)over[2] - 26) <= 1);
        CHECK(memcmp(px, cold, (size_t)fb_w * fb_h * 4) == 0);
        free(px);
        free(cold);
      }
      CHECK(epoxy_glGetError() == GL_NO_ERROR && feedback_loops == 0);
      test_view_tid = 0;
      glDeleteTextures(1, &test_view_tex);
      test_view_tex = 0;
    }
    target_fb = was_fb;
    fb_w = was_w;
    fb_h = was_h;
    cur_w = was_cw;
    cur_h = was_ch;
    cur_scale = was_sc;
  }
  if (failed == f0) printf("gles_render: vertex_attrib_budget ok\n");
}

// What the main vertex shader works out for an instance (adaptive glass's state, adaptive ink) reaches its pixels in
// flat varyings: a triangle's last vertex's in GLES, its first one's on ANGLE over a Vulkan without
// VK_EXT_provoking_vertex. So both say the same: a quad's vertices read back (transform feedback), its state's slot a
// value no instance carries.
static void flat_either_vertex_test(void) {
  int f0 = failed;
  enum { VARYINGS = 3, FLOATS = 6 * VARYINGS * 4 };
  static const char *const names[VARYINGS] = {"v_pad", "v_packed", "v_color"};
  static const struct {
    const char *name;
    int slot, kind;
    float pad_w;
  } cases[] = {{"liquid_plain", MB_PROG_LIQUID_PLAIN, 6, 0.0f},
               {"liquid_single", MB_PROG_LIQUID_SINGLE, 6, 0.0f},
               {"liquid_merged", MB_PROG_LIQUID_MERGED, 6, 2.0f},
               {"ink fill", MB_PROG_UI_AD, 0, -24.0f},
               {"ink glyph", MB_PROG_UI_AD, 7, 24.0f},
               {"ink line", MB_PROG_UI_AD, 10, 24.0f},
               {"ink shape", MB_PROG_UI_AD, 11, 24.0f},
               {"ink quad", MB_PROG_UI_AD, 18, 24.0f}};
  GLuint inst = 0, state = 0, buf = 0;
  glGenTextures(1, &inst);
  glGenTextures(1, &state);
  glGenBuffers(1, &buf);
  glBindVertexArray(vao);
  glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, buf);
  glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, FLOATS * sizeof(float), NULL, GL_STREAM_READ);
  glEnable(GL_RASTERIZER_DISCARD);
  for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
    char fs_head[MB_FS_HEAD];
    prog_src src = prog_src_of(cases[c].slot, fs_head, sizeof fs_head);
    GLuint vs = compile2(GL_VERTEX_SHADER, src.vs_head, src.vs_body, src.tag);
    GLuint fs = compile2(GL_FRAGMENT_SHADER, src.fs_head, src.fs_body, src.tag);
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glTransformFeedbackVaryings(p, VARYINGS, names, GL_INTERLEAVED_ATTRIBS);
    glLinkProgram(p);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint linked = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &linked);
    CHECK(linked == GL_TRUE);
    if (linked != GL_TRUE) {
      glDeleteProgram(p);
      continue;
    }
    int glass = cases[c].kind == 6;
    // a dark ink, or a light adaptive glass (slot 14 below -0.5), its state looked up round (50, 50)
    float a[MB_INST];
    rect_at(a, 20, 30, 60, 40, cases[c].kind, 0.1, 0.1, 0.1, 0, 150.0, 300.0);
    a[11] = glass ? 0.4f : 0.8f;
    if (glass) a[8] = a[9] = a[10] = 0.99f;
    a[14] = glass ? -1.0f : a[14];
    a[20] = -5.0f;
    a[21] = a[22] = 50.0f;
    a[23] = cases[c].pad_w;
    glActiveTexture(GL_TEXTURE7);
    glBindTexture(GL_TEXTURE_2D, inst);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 16, 1, 0, GL_RGBA, GL_FLOAT, a);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    // (the slot: 0x4000 of 0xffff for glass, light; whole for ink, of a light slot turned dark, code 255)
    const uint8_t px[4] = {glass ? 0x40 : 0xff, glass ? 0 : 0xff, glass ? 0 : 0xff, 0};
    glActiveTexture(GL_TEXTURE5);
    glBindTexture(GL_TEXTURE_2D, state);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glUseProgram(p);
    static const struct {
      const char *name;
      int unit;
    } samplers[] = {{"u_atlas", 0}, {"u_img", 1}, {"u_bd", 2}, {"u_catlas", 4}, {"u_ad", 5}, {"u_veil", 6}, {"u_inst", 7}};
    for (size_t i = 0; i < sizeof samplers / sizeof samplers[0]; i++)
      glUniform1i(glGetUniformLocation(p, samplers[i].name), samplers[i].unit);
    glUniform2f(glGetUniformLocation(p, "u_vp"), 150.0f, 300.0f);
    glUniform1f(glGetUniformLocation(p, "u_scale"), 2.0f);
    glUniform4f(glGetUniformLocation(p, "u_gb"), 20.0f, 30.0f, 80.0f, 70.0f);
    glUniform4f(glGetUniformLocation(p, "u_ad_box"), 50.0f, 50.0f, 30.0f, 20.0f);
    glUniform1i(glGetUniformLocation(p, "u_ad_n"), 1);
    glUniform1i(glGetUniformLocation(p, "u_ad_cur"), 1);
    glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, buf);
    glBeginTransformFeedback(GL_TRIANGLES);
    epoxy_glDrawArraysInstanced(GL_TRIANGLES, 0, 6, 1);
    glEndTransformFeedback();
    const float *v = glMapBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0, FLOATS * sizeof(float), GL_MAP_READ_BIT);
    CHECK(v != NULL);
    if (v) {
      for (int t = 0; t < 2; t++) {
        const float *first = v + t * 3 * VARYINGS * 4, *last = first + 2 * VARYINGS * 4;
        int same = memcmp(first, last, VARYINGS * 4 * sizeof(float)) == 0;
        // (worked out, not as the instance has it: the slot's state, or the dark ink made light)
        int made = glass ? fabsf(last[0] - 16384.0f / 65535.0f) < 1e-4f : last[8] > 0.5f;
        if (!same || !made)
          fprintf(stderr, "gles_render_test: flat %s triangle %d: first pad.x %.4f ink %.4f, last pad.x %.4f ink %.4f\n",
                  cases[c].name, t, first[0], first[8], last[0], last[8]);
        CHECK(same);
        CHECK(made);
      }
      glUnmapBuffer(GL_TRANSFORM_FEEDBACK_BUFFER);
    }
    glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, 0);
    glUseProgram(0);
    glDeleteProgram(p);
  }
  glDisable(GL_RASTERIZER_DISCARD);
  glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, 0);
  glDeleteBuffers(1, &buf);
  glDeleteTextures(1, &inst);
  glDeleteTextures(1, &state);
  gl_use(0);
  main_bindings();
  CHECK(epoxy_glGetError() == GL_NO_ERROR);
  if (failed == f0) printf("gles_render: flat_either_vertex ok\n");
}

// texel (x, y) of an RGBA32F texture read back (its own framebuffer); 0 where it cannot be read
static int inst_texel(GLuint tex, int x, int y, float out[4]) {
  GLuint rfb = 0;
  GLint was = 0;
  epoxy_glGetIntegerv(GL_FRAMEBUFFER_BINDING, &was);
  glGenFramebuffers(1, &rfb);
  glBindFramebuffer(GL_FRAMEBUFFER, rfb);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
  int ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
  if (ok) glReadPixels(x, y, 1, 1, GL_RGBA, GL_FLOAT, out);
  glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)was);
  glDeleteFramebuffers(1, &rfb);
  (void)epoxy_glGetError();
  return ok;
}

static int test_gs_cur(void) { return gs.cur; }

static int inst_rings_empty(void) {
  int e = inst_tex == 0 && inst_tex_rows == 0 && inst_tex_slot == 0 && bl_comp_slot == 0;
  for (int i = 0; i < MB_INST_RING; i++) e = e && !inst_tex_ring[i] && !inst_tex_rows_ring[i];
  for (int i = 0; i < MB_BL_COMP_RING; i++) e = e && !bl_comp_ring[i];
  return e;
}

// The instances' textures a ring (gles_render.h inst_tex_ring, bl_comp_ring): each frame writes the next of
// MB_INST_RING, the fifth the first again with no texture made; a native view's c2 patched into the frame's alone;
// each blur layer composite the next of MB_BL_COMP_RING, the ninth the first again, unit 7 the frame's after it; a
// ring grown, trimmed (mb_render_trim, gl_finish_oom_trim) and forgotten with a context, then made again; the
// pixels the same throughout.
static void inst_ring_test(GLuint fb) {
  int f0 = failed;
  GLuint was_fb = target_fb;
  int was_w = fb_w, was_h = fb_h;
  double was_cw = cur_w, was_ch = cur_h, was_sc = cur_scale;
  target_fb = fb;
  fb_w = 300;
  fb_h = 600;
  cur_w = 150.0;
  cur_h = 300.0;
  cur_scale = 2.0;
  float sc[2 * MB_INST];
  rect_at(sc, 0, 0, 150, 300, 0, 0.1, 0.2, 0.3, 0, 150.0, 300.0);
  rect_at(sc + MB_INST, 20, 30, 64, 48, 0, 0.9, 0.5, 0.1, 0, 150.0, 300.0);
  mb_render_trim();
  CHECK(inst_rings_empty());
  gl_present(sc, 2, 0.0, 0.0, 0.0);
  (void)mb_render_take_gpu_error();
  unsigned char *ref = NULL;
  // five frames: four textures, the fifth frame the first's again
  GLuint seen[5] = {0};
  int made0 = rgba32f_made;
  int made4 = 0;
  for (int k = 0; k < 5; k++) {
    int up0 = inst_uploads;
    if (k == 4) made4 = rgba32f_made;
    draw_kept();
    seen[k] = inst_tex;
    CHECK(inst_tex != 0 && inst_tex == inst_tex_ring[inst_tex_slot] && inst_tex_rows == inst_tex_rows_ring[inst_tex_slot]);
    CHECK(inst_uploads == up0 + 1);
    unsigned char *px = pixels_of_fb(fb);
    if (!ref) ref = px;
    else {
      CHECK(memcmp(px, ref, (size_t)fb_w * fb_h * 4) == 0);
      free(px);
    }
  }
  for (int a = 0; a < 4; a++)
    for (int b = a + 1; b < 4; b++) CHECK(seen[a] != seen[b]);
  CHECK(seen[4] == seen[0]);
  CHECK(rgba32f_made == made4);
  CHECK(rgba32f_made - made0 <= MB_INST_RING);
  for (int i = 0; i < MB_INST_RING; i++) {
    int hit = 0;
    for (int k = 0; k < 4; k++) hit += inst_tex_ring[i] == seen[k];
    CHECK(hit == 1);
  }
  printf("gles_render: inst_ring frames %u %u %u %u %u made=%d\n", seen[0], seen[1], seen[2], seen[3], seen[4],
         rgba32f_made - made0);
  // a native view's c2: the frame's texture alone (instance 1's texel 3 in row 0)
  {
    const float in[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    inst_patch_c2(1, in);
    CHECK(last_f32_sub_tex == inst_tex && last_f32_sub_w == 1 && last_f32_sub_h == 1);
    int read = 0;
    for (int i = 0; i < MB_INST_RING; i++) {
      float t[4] = {-1, -1, -1, -1};
      if (!inst_texel(inst_tex_ring[i], 16 + 3, 0, t)) continue;
      read++;
      if (inst_tex_ring[i] == inst_tex) CHECK(t[0] == 0.25f && t[1] == 0.5f && t[2] == 0.75f && t[3] == 1.0f);
      else CHECK(t[0] == sc[MB_INST + 12] && t[1] == sc[MB_INST + 13] && t[2] == sc[MB_INST + 14] && t[3] == sc[MB_INST + 15]);
    }
    printf("gles_render: inst_ring patch c2 read back from %d of %d\n", read, MB_INST_RING);
    // (RGBA32F readable as a framebuffer here or not at all: never some slots read and the rest let pass)
    CHECK(read == 0 || read == MB_INST_RING);
    int f32_rb = 0;
    {
      const char *ext = (const char *)glGetString(GL_EXTENSIONS);
      f32_rb = ext && strstr(ext, "GL_EXT_color_buffer_float") != NULL;
    }
    if (f32_rb) CHECK(read == MB_INST_RING);
  }
  // nine composites: eight textures, the ninth the first's; unit 7 the frame's after each; nothing drawn (an empty rect)
  {
    draw_kept();
    float comp[MB_INST];
    memset(comp, 0, sizeof comp);
    GLuint cs[9] = {0};
    int made1 = rgba32f_made;
    for (int k = 0; k < 9; k++) {
      draw_comp(comp, 0);
      cs[k] = bl_comp_ring[bl_comp_slot];
      CHECK(cs[k] != 0);
      CHECK(last_f32_sub_tex == cs[k] && last_f32_sub_w == 16 && last_f32_sub_h == 1);
      GLint unit = 0, bound = 0;
      epoxy_glGetIntegerv(GL_ACTIVE_TEXTURE, &unit);
      epoxy_glActiveTexture(GL_TEXTURE7);
      epoxy_glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
      epoxy_glActiveTexture((GLenum)unit);
      CHECK((GLuint)bound == inst_tex);
    }
    for (int a = 0; a < 8; a++)
      for (int b = a + 1; b < 8; b++) CHECK(cs[a] != cs[b]);
    CHECK(cs[8] == cs[0]);
    CHECK(rgba32f_made - made1 <= MB_BL_COMP_RING);
    glActiveTexture(GL_TEXTURE0);
    unsigned char *px = pixels_of_fb(fb);
    CHECK(memcmp(px, ref, (size_t)fb_w * fb_h * 4) == 0);
    free(px);
  }
  // grown: the slot written holds them, the others as they were
  {
    int32_t n = 64 * 16 + 70;
    float *many = calloc((size_t)n, MB_INST * sizeof(float));
    int rows_before[MB_INST_RING];
    for (int i = 0; i < MB_INST_RING; i++) rows_before[i] = inst_tex_rows_ring[i];
    int s_next = (inst_tex_slot + 1) & (MB_INST_RING - 1);
    CHECK(inst_upload(many, n, NULL));
    CHECK(inst_tex_slot == s_next && inst_tex == inst_tex_ring[s_next] && inst_tex_rows >= 18 &&
          inst_tex_rows_ring[s_next] == inst_tex_rows);
    for (int i = 0; i < MB_INST_RING; i++)
      if (i != s_next) CHECK(inst_tex_rows_ring[i] == rows_before[i]);
    glActiveTexture(GL_TEXTURE0);
    free(many);
    CHECK(epoxy_glGetError() == GL_NO_ERROR);
  }
  // trimmed (mb_render_trim, gl_finish_oom_trim) and forgotten (a context made anew): none left, made again the same
  for (int way = 0; way < 3; way++) {
    GLuint names[MB_INST_RING + MB_BL_COMP_RING];
    int nn = 0;
    for (int k = 0; k < 2; k++) draw_kept();
    draw_comp((float[MB_INST]){0}, 0);
    glActiveTexture(GL_TEXTURE0);
    for (int i = 0; i < MB_INST_RING; i++) if (inst_tex_ring[i]) names[nn++] = inst_tex_ring[i];
    for (int i = 0; i < MB_BL_COMP_RING; i++) if (bl_comp_ring[i]) names[nn++] = bl_comp_ring[i];
    CHECK(nn >= 2);
    if (way == 0) mb_render_trim();
    else if (way == 1) {
      gl_oom_trim_pending = 1;
      gl_finish_oom_trim();
    } else {
      inst_tex_forget();
    }
    CHECK(inst_rings_empty());
    int alive = 0;
    for (int i = 0; i < nn; i++) alive += glIsTexture(names[i]) ? 1 : 0;
    if (way < 2) CHECK(alive == 0);
    else {
      // (forgotten, never deleted: a context made anew takes its textures with it)
      CHECK(alive == nn);
      glDeleteTextures(nn, names);
    }
    draw_kept();
    CHECK(inst_tex != 0 && inst_tex == inst_tex_ring[inst_tex_slot]);
    unsigned char *px = pixels_of_fb(fb);
    CHECK(memcmp(px, ref, (size_t)fb_w * fb_h * 4) == 0);
    free(px);
  }
  // timed by stage: the instances uploaded in no stage, main's closed first where the target's validation (a target
  // neither the canvas nor the surface checked: bound before the upload) opened it; main opened again as the target is
  // bound, the frame drawn the same
  {
    gl_gpu_stages_enable(1, test_gs_proc);
    if (gs_ready()) {
      glFinish();
      gs_poll();
      memset(gs.pending, 0, sizeof gs.pending);
      for (int k = 0; k < 2; k++) {
        inst_up_stage_n = inst_up_stage_main = 0;
        inst_up_stage_on = 1;
        int r;
        if (k == 0) {
          // (a frame as a host draws it)
          gl_present(sc, 2, 0.0, 0.0, 0.0);
          r = -1;
        } else {
          // (main open as the frame's instances are uploaded: the target bound first)
          memset(gs.pending, 0, sizeof gs.pending);
          gs_frame_begin();
          CHECK(gs.timing);
          gl_bind_fb(GL_FRAMEBUFFER, target_fb);
          CHECK(gs.cur == MB_GS_MAIN);
          r = gs.slot;
          draw_into(target_fb, 0);
          CHECK(gs.timing && gs.cur == MB_GS_MAIN);
          int mains = 0;
          for (int i = 0; i < gs.n[r]; i++) mains += gs.stage[r][i] == MB_GS_MAIN;
          // (main's query before the upload, ended, and main's again after it)
          CHECK(mains >= 2);
          gs_frame_end();
        }
        inst_up_stage_on = 0;
        printf("gles_render: inst_ring timed %s uploads=%d in_main=%d\n", k ? "main_open" : "frame", inst_up_stage_n,
               inst_up_stage_main);
        CHECK(inst_up_stage_n >= 1 && inst_up_stage_main == 0);
        unsigned char *px = pixels_of_fb(fb);
        CHECK(memcmp(px, ref, (size_t)fb_w * fb_h * 4) == 0);
        free(px);
        glFinish();
        gs_poll();
        memset(gs.pending, 0, sizeof gs.pending);
      }
    } else {
      printf("gles_render: inst_ring timed: no timer queries here\n");
    }
    gl_gpu_stages_enable(0, NULL);
  }
  CHECK(mb_render_take_gpu_error() == 0);
  CHECK(epoxy_glGetError() == GL_NO_ERROR);
  free(ref);
  target_fb = was_fb;
  fb_w = was_w;
  fb_h = was_h;
  cur_w = was_cw;
  cur_h = was_ch;
  cur_scale = was_sc;
  if (failed == f0) printf("gles_render: inst_ring ok\n");
}

static int usage(void) {
  fprintf(stderr, "usage: gles_render_test [--part=k/N | --list-parts=N]  (1 <= k <= N <= %d)\n", SEG_COUNT);
  return 2;
}

#ifdef MB_TEST_GPU3D
#include "gles_gpu3d_test.h"
#endif

// A process that exits while programs are made ahead as Android's host makes them (INVAR_TEST_AHEAD_EXIT), watched by
// the one that started it: `stuck` a thread that never comes back, `unsaid` the same with the exit code not said to
// the host, `quick` one that ends soon after it is told to stop, <n> the real programs, n microseconds into them.
#define AHEAD_TEST_CODE 7
typedef struct {
  EGLDisplay dpy;
  EGLContext ctx;
  const char *kind;
  FILE *said;
  atomic_int runs, over, crossed, made, app, app_left, started, driver, driver_left;
  _Atomic uint64_t exit_ns, app_ns;
} ahead_test_state;
static ahead_test_state *ahead_test;  // (shared by the two processes)
static unsigned ahead_test_gen;
static int ahead_test_left(void) { return atomic_load(&ahead_test->runs) - atomic_load(&ahead_test->over); }
static void *ahead_test_run(void *arg) {
  int before = atomic_fetch_add(&ahead_test->runs, 1);
  if (atomic_load(&ahead_test->over) != before) atomic_store(&ahead_test->crossed, 1);
  const char *kind = arg;
  if (!strcmp(kind, "brief")) {
    usleep(20000);
  } else if (!strcmp(kind, "stuck") || !strcmp(kind, "unsaid")) {
    for (;;) pause();
  } else if (!strcmp(kind, "quick")) {
    while (gl_progs_ahead_live(ahead_test_gen)) usleep(1000);
    usleep(20000);
  } else {
    eglBindAPI(EGL_OPENGL_ES_API);
    eglMakeCurrent(ahead_test->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ahead_test->ctx);
    atomic_store(&ahead_test->made, gl_progs_ahead(ahead_test_gen));
    eglMakeCurrent(ahead_test->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglReleaseThread();
  }
  atomic_fetch_add(&ahead_test->over, 1);
  return NULL;
}
// The app's own exit handler: run whichever way the process ends, what it prints written.
static void ahead_test_app(void) {
  atomic_store(&ahead_test->app_ns, ahead_monotonic_ns());
  atomic_store(&ahead_test->app_left, ahead_test_left());
  atomic_fetch_add(&ahead_test->app, 1);
  if (ahead_thread_start(ahead_test_run, "brief")) atomic_store(&ahead_test->started, 1);
  fputc('x', ahead_test->said);
}
// A driver's (another library's, there before the app's).
static void ahead_test_driver(void *arg) {
  (void)arg;
  atomic_store(&ahead_test->driver_left, ahead_test_left());
  atomic_fetch_add(&ahead_test->driver, 1);
}
static int ahead_exit_test(EGLDisplay dpy, EGLConfig cfg, EGLContext share, const EGLint *attrs) {
  extern int __cxa_atexit(void (*fn)(void *), void *arg, void *dso);
  static int driver_dso;
  __cxa_atexit(ahead_test_driver, NULL, &driver_dso);
#ifdef __SANITIZE_THREAD__
  // (TSan's `atexit` does not keep whose the handler is)
  extern void *__dso_handle __attribute__((visibility("hidden")));
  __cxa_atexit((void (*)(void *))ahead_test_app, NULL, &__dso_handle);
#else
  atexit(ahead_test_app);
#endif
  char *kind = (char *)ahead_test->kind;
  ahead_test_gen = ahead_gen;
  ahead_test->dpy = dpy;
  ahead_test->ctx = eglCreateContext(dpy, cfg, share, attrs);
  if (ahead_test->ctx == EGL_NO_CONTEXT) return 1;
  // (as long as it takes on a busy machine: that it comes back sooner is what is asked)
  if (!strcmp(kind, "quick")) ahead_exit_wait_ns = 60000000000ull;
  // (two that make nothing, then the one asked for: each after the one before)
  if (!ahead_thread_start(ahead_test_run, "brief") || !ahead_thread_start(ahead_test_run, "brief") ||
      !ahead_thread_start(ahead_test_run, kind))
    return 1;
  while (atomic_load(&ahead_test->runs) < 3) usleep(100);
  usleep((useconds_t)atoi(kind));
  if (strcmp(kind, "unsaid")) {
    ahead_exit_with(AHEAD_TEST_CODE);
    ahead_exit_with(1);  // (said too late)
  }
  atomic_store(&ahead_test->exit_ns, ahead_monotonic_ns());
  exit(AHEAD_TEST_CODE);
}
// Forks the process that exits, before any thread or driver. 0 in it; else 1 + what this one returns.
static int ahead_exit_watch(const char *kind) {
  ahead_test = mmap(NULL, sizeof *ahead_test, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (ahead_test == MAP_FAILED || !(ahead_test->said = tmpfile())) return 2;
  ahead_test->kind = kind;
  pid_t pid = fork();
  if (pid == 0) {
    alarm(120);  // (one that never ends is a failure, not a wait)
    return 0;
  }
  int st = 0;
  if (pid < 0 || waitpid(pid, &st, 0) != pid) return 2;
  uint64_t end = ahead_monotonic_ns(), t0 = atomic_load(&ahead_test->exit_ns);
  int code = WIFEXITED(st) ? WEXITSTATUS(st) : -WTERMSIG(st), cut = !ahead_test->driver;
  int ms = (int)((end - t0) / 1000000), wait_ms = (int)((ahead_test->app_ns - t0) / 1000000);
  struct stat sb = {0};
  fstat(fileno(ahead_test->said), &sb);
  printf("gles_render: exit %s: code %d, %d ms (app's handler after %d ms), threads left %d, driver's handler %s\n", kind,
         code, ms, wait_ms, ahead_test->app_left, cut ? "left out" : "run");
  CHECK(code == AHEAD_TEST_CODE);
  CHECK(ahead_test->app == 1 && sb.st_size == 1);
  CHECK(!ahead_test->started && !ahead_test->crossed);
  if (!strcmp(kind, "stuck")) {
    CHECK(cut && wait_ms >= 300 && ms < 5000);
  } else if (!strcmp(kind, "unsaid")) {
    CHECK(!cut && ahead_test->driver_left == 1 && wait_ms >= 300 && ms < 5000);
  } else if (!strcmp(kind, "quick")) {
    CHECK(!cut && !ahead_test->driver_left && ms < 30000);
  } else {
    // (the driver's handlers never with a thread in it, never left out without one; not every program waited for)
    CHECK(cut ? ahead_test->app_left == 1 : !ahead_test->driver_left);
    CHECK(ahead_test->made < MB_SLOTS);
  }
  return 1 + failed;
}

int main(int argc, char **argv) {
  // (no argument, or exactly one of them)
  int list_n = 0;
  if (argc > 2) return usage();
  if (argc == 2 && !(list_n = parse_list_parts(argv[1])) && !parse_part(argv[1], &part_k, &part_n)) return usage();
  seg_plan(list_n ? list_n : part_n);
  {
    // every segment in exactly one part, each part some
    int per[SEG_COUNT + 1] = {0};
    int np = list_n ? list_n : part_n;
    for (int s = 0; s < SEG_COUNT; s++) {
      if (seg_part[s] < 1 || seg_part[s] > np) {
        fprintf(stderr, "gles_render_test: segment %s in no part\n", seg_info[s].name);
        return 1;
      }
      per[seg_part[s]]++;
    }
    for (int q = 1; q <= np; q++)
      if (per[q] == 0) {
        fprintf(stderr, "gles_render_test: part %d/%d has no segment\n", q, np);
        return 1;
      }
  }
  if (list_n) {
    for (int s = 0; s < SEG_COUNT; s++) printf("%d/%d %s %d\n", seg_part[s], list_n, seg_info[s].name, seg_info[s].ms);
    return 0;
  }
  seg_times = getenv("GLES_RENDER_TEST_SEG_TIMES") != NULL;
  const char *ahead_exit = getenv("INVAR_TEST_AHEAD_EXIT");
  if (ahead_exit) {
    int rc = ahead_exit_watch(ahead_exit);
    if (rc) return rc - 1;
  } else SEG(surface_thread) {
    surface_thread_test();
    if (!failed) puts("gles_render: surface_thread ok");
  }
  if (failed) return 1;
  EGLDisplay dpy = eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
  if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL)) {
    fprintf(stderr, "gles_render_test: no surfaceless EGL display\n");
    return 1;
  }
  eglBindAPI(EGL_OPENGL_ES_API);
  // (RGBA 8888 as a phone's window: chat_scroll_profile draws onto a pbuffer of it as framebuffer 0)
  static const EGLint cfg_want[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                                    EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                                    EGL_NONE};
  EGLConfig cfg = NULL;
  EGLint ncfg = 0;
  eglChooseConfig(dpy, cfg_want, &cfg, 1, &ncfg);
  static const EGLint ctx_attrs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE};
  EGLContext ctx = eglCreateContext(dpy, ncfg > 0 ? cfg : EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, ctx_attrs);
  if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
    fprintf(stderr, "gles_render_test: failed to create GLES3 context\n");
    return 1;
  }

  atlas_storage_bytes = 0;
  gl_setup();
  if (ahead_exit) return ahead_exit_test(dpy, ncfg > 0 ? cfg : EGL_NO_CONFIG_KHR, ctx, ctx_attrs);

#ifdef MB_TEST_GPU3D
  if (getenv("INVAR_TEST_GPU3D")) return test_gpu3d(dpy, cfg, ctx, ctx_attrs);
#endif

  // 0) a context set up compiles no program: each is made as a frame first draws with it (gles_render.h use_prog)
  SEG(lazy_setup) {
    CHECK(atlas && !catlas && stand_catlas && gl_atlas_have[1] == 1);
    CHECK(gl_atlas_tex_side[0] == 1024 && gl_atlas_tex_side[1] == 0);
    CHECK(gl_atlas_initial_side(0) == 1024 && gl_atlas_initial_side(1) == 0);
    CHECK(gl_atlas_pages(1, 1) && !catlas && atlas_storage_bytes == 1048580);
    printf("gles_render: initial atlas storage %zu bytes\n", atlas_storage_bytes);
    CHECK(shader_compiles == 0);
    int none = 1;
    for (int k = 0; k < MB_PROGS; k++) none &= progs[k].p == 0;
    CHECK(none && prog_flat == 0 && prog_rect == 0 && post == 0 && ad_prog == 0 && veil_prog == 0);
    CHECK(vs_main == 0 && vs_main_ad == 0 && vs_main_glass == 0 && vs_post == 0);
    printf("gles_render: lazy_setup_compiles_none ok\n");
  }

  GLuint test_tex = 0, test_fb = 0;
  fb_w = 300;
  fb_h = 600;
  cur_w = 150.0;
  cur_h = 300.0;
  cur_scale = 2.0;
  glGenTextures(1, &test_tex);
  glBindTexture(GL_TEXTURE_2D, test_tex);
  glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
  glGenFramebuffers(1, &test_fb);
  glBindFramebuffer(GL_FRAMEBUFFER, test_fb);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, test_tex, 0);
  CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
  target_fb = test_fb;
  gl_set_fixed_dt(1.0 / 120.0);

  size_t px_bytes = (size_t)fb_w * (size_t)fb_h * 4;

  // 1) 5-capture scene (non-overlapping float + bottom scrim + overlapping composer + top scrim + top bar)
  //    with trailing kind-12 shape segments: verify byte-exact parity, lookahead batching, instance upload trim, and blit/resolve reduction.
  SEG(five_capture) {
    float scene[64 * MB_INST];
    int n = 0;
    for (int i = 0; i < 6; i++) {
      rect_at(scene + n * MB_INST, 4, i * 48.0, 142, 40, 0, 0.2 + 0.1 * i, 0.5, 0.8 - 0.1 * i, 0, 150.0, 300.0);
      n++;
    }
    // Shape A (under top bar glass, atlas tile at (0, 0, 16, 16))
    int idx_a = n;
    rect_at(scene + n * MB_INST, 20, 14, 16, 16, 11, 0.9, 0.2, 0.2, 0, 150.0, 300.0);
    scene[n * MB_INST + 12] = 0.0;
    scene[n * MB_INST + 13] = 0.0;
    scene[n * MB_INST + 14] = 16.0;
    scene[n * MB_INST + 15] = 16.0;
    n++;
    // Shape B (mid-screen outside all glass, atlas tile at (16, 0, 16, 16))
    int idx_b = n;
    rect_at(scene + n * MB_INST, 20, 140, 16, 16, 11, 0.2, 0.9, 0.2, 0, 150.0, 300.0);
    scene[n * MB_INST + 12] = 16.0;
    scene[n * MB_INST + 13] = 0.0;
    scene[n * MB_INST + 14] = 16.0;
    scene[n * MB_INST + 15] = 16.0;
    n++;
    // Shape C (under top bar glass, atlas tile at (32, 0, 16, 16))
    int idx_c = n;
    rect_at(scene + n * MB_INST, 50, 14, 16, 16, 11, 0.2, 0.2, 0.9, 0, 150.0, 300.0);
    scene[n * MB_INST + 12] = 32.0;
    scene[n * MB_INST + 13] = 0.0;
    scene[n * MB_INST + 14] = 16.0;
    scene[n * MB_INST + 15] = 16.0;
    n++;
    // Glass 1: float pill (tid=-1, y=180..210)
    rect_at(scene + n * MB_INST, 110, 180, 32, 30, 6, 1.0, 1.0, 1.0, -1, 150.0, 300.0);
    scene[n * MB_INST + 4] = 15.0;
    scene[n * MB_INST + 6] = 1.15;
    scene[n * MB_INST + 7] = 1.2;
    scene[n * MB_INST + 11] = 0.404;
    scene[n * MB_INST + 12] = 0.25;
    scene[n * MB_INST + 13] = 10.0;
    scene[n * MB_INST + 14] = -1.0;
    scene[n * MB_INST + 21] = 20.0;
    scene[n * MB_INST + 22] = 0.06;
    n++;
    // Glass 2: bottom progressive scrim (tid=-2, y=268..300) — independent of Glass 1
    rect_at(scene + n * MB_INST, 0, 268, 150, 32, 5, 0.96, 0.96, 0.97, -2, 150.0, 300.0);
    scene[n * MB_INST + 6] = 1.0;
    scene[n * MB_INST + 7] = 8.5;
    scene[n * MB_INST + 11] = 0.0;
    scene[n * MB_INST + 15] = 1.0;
    scene[n * MB_INST + 22] = -1.0;
    scene[n * MB_INST + 52] = 268.0;
    scene[n * MB_INST + 53] = 18.0;
    n++;
    // Glass 3: composer overlapping Glass 2 (tid=-3, y=246..292)
    rect_at(scene + n * MB_INST, 8, 246, 134, 46, 6, 1.0, 1.0, 1.0, -3, 150.0, 300.0);
    scene[n * MB_INST + 4] = 23.0;
    scene[n * MB_INST + 6] = 1.15;
    scene[n * MB_INST + 7] = 1.2;
    scene[n * MB_INST + 11] = 0.404;
    scene[n * MB_INST + 12] = 0.25;
    scene[n * MB_INST + 13] = 10.0;
    scene[n * MB_INST + 14] = -1.0;
    scene[n * MB_INST + 21] = 20.0;
    scene[n * MB_INST + 22] = 0.06;
    n++;
    // Glass 4: top progressive scrim (tid=-4, y=0..48) — independent of Glass 1..3
    rect_at(scene + n * MB_INST, 0, 0, 150, 48, 5, 0.96, 0.96, 0.97, -4, 150.0, 300.0);
    scene[n * MB_INST + 6] = 1.0;
    scene[n * MB_INST + 7] = 8.5;
    scene[n * MB_INST + 11] = 0.0;
    scene[n * MB_INST + 15] = 1.0;
    scene[n * MB_INST + 22] = -1.0;
    scene[n * MB_INST + 54] = 48.0;
    scene[n * MB_INST + 55] = 48.0;
    n++;
    // Glass 5: top bar overlapping Glass 4 (tid=-5, y=4..40)
    rect_at(scene + n * MB_INST, 8, 4, 134, 36, 6, 1.0, 1.0, 1.0, -5, 150.0, 300.0);
    scene[n * MB_INST + 4] = 18.0;
    scene[n * MB_INST + 6] = 1.15;
    scene[n * MB_INST + 7] = 1.2;
    scene[n * MB_INST + 11] = 0.404;
    scene[n * MB_INST + 12] = 0.25;
    scene[n * MB_INST + 13] = 10.0;
    scene[n * MB_INST + 14] = -1.0;
    scene[n * MB_INST + 21] = 20.0;
    scene[n * MB_INST + 22] = 0.06;
    n++;
    int drawn_pieces = n;

    // Reference render with lookahead forced off
    glass_forget();
    gl_adaptive_reset();
    lookahead_force_off = 1;
    reset_counters(test_fb);
    gl_present(scene, n, 0.95, 0.95, 0.96);
    int ref_resolves = target_fb_resolves;
    int ref_blits = fb_blits;
    int ref_binds = fb_binds;
    unsigned char *px_ref = pixels_of_fb(test_fb);

    // Optimized render with lookahead enabled (its chain off: what an untouched region alone batches)
    glass_forget();
    gl_adaptive_reset();
    lookahead_force_off = 0;
    lookahead_chain_off = 1;
    lookahead_batched = 0;
    reset_counters(test_fb);
    gl_present(scene, n, 0.95, 0.95, 0.96);
    int opt_resolves = target_fb_resolves;
    int opt_blits = fb_blits;
    int opt_binds = fb_binds;
    unsigned char *px_opt = pixels_of_fb(test_fb);
    int md = max_pixel_diff(px_ref, px_opt, px_bytes);
    CHECK(md == 0);
    CHECK(memcmp(px_ref, px_opt, px_bytes) == 0);
    CHECK(lookahead_batched == 2);
    CHECK(opt_resolves < ref_resolves);
    CHECK(inst_uploads == 1);
    CHECK(inst_upload_bytes == (size_t)drawn_pieces * MB_INST * sizeof(float));
    // Direct-to-slot blur: 6 capture blits (Glass 2's tightened 2x height h=79 is odd, adding +1 blit_half_of tail-row
    // blit) + 3 ad_fb blits = 9 total blits (zero slot_fill blits).
    CHECK(opt_blits == ref_blits && opt_blits == 9);
    printf("gles_render_test: 5-glass scene max_diff=%d resolves=%d->%d blits=%d->%d fb_binds=%d->%d inst_bytes=%zu (full=%zu)\n",
           md, ref_resolves, opt_resolves, ref_blits, opt_blits, ref_binds, opt_binds, inst_upload_bytes,
           (size_t)n * MB_INST * sizeof(float));
    // The chain on: the composer over the bottom scrim and the top bar over the top scrim captured off target_fb too,
    // the scrims drawn under them in lv[0]: target_fb resolved once, the frame the same to the byte.
    glass_forget();
    gl_adaptive_reset();
    lookahead_chain_off = 0;
    lookahead_batched = 0;
    lookahead_chained = 0;
    reset_counters(test_fb);
    gl_present(scene, n, 0.95, 0.95, 0.96);
    int chain_resolves = target_fb_resolves;
    unsigned char *px_chain = pixels_of_fb(test_fb);
    CHECK(memcmp(px_ref, px_chain, px_bytes) == 0);
    CHECK(lookahead_chained == 2 && lookahead_batched == 4);
    CHECK(chain_resolves == 1);
    printf("gles_render_test: 5-glass scene chained=%d resolves=%d->%d\n", lookahead_chained, opt_resolves,
           chain_resolves);
    free(px_chain);
    free(px_ref);
    free(px_opt);

    // 2) Exact kind-11 atlas-tile invalidation under glass:
    //    mutating Shape B (outside all glass) must NOT invalidate any blur;
    //    mutating Shape A or Shape C (under top bar glass) MUST invalidate and match fresh render.
    int b0 = blurs_made;
    scene[idx_b * MB_INST + 12] = 48.0;
    gl_present(scene, n, 0.95, 0.95, 0.96);
    CHECK(blurs_made == b0);
    scene[idx_a * MB_INST + 12] = 64.0;
    gl_present(scene, n, 0.95, 0.95, 0.96);
    CHECK(blurs_made > b0);
    CHECK(surface_as_fresh(test_fb));
    int b1 = blurs_made;
    scene[idx_c * MB_INST + 12] = 80.0;
    gl_present(scene, n, 0.95, 0.95, 0.96);
    CHECK(blurs_made > b1);
    CHECK(surface_as_fresh(test_fb));
  }

  // 3) 2-capture independent glass scene: top bar + bottom tab bar batch into 1 lookahead + 1 batched ad_fb update (3 blits).
  SEG(two_capture) {
    float home[16 * MB_INST];
    int hn = 0;
    rect_at(home + hn * MB_INST, 0, 0, 150, 300, 0, 0.85, 0.88, 0.92, 0, 150.0, 300.0);
    hn++;
    rect_at(home + hn * MB_INST, 8, 4, 134, 36, 6, 1.0, 1.0, 1.0, -1, 150.0, 300.0);
    home[hn * MB_INST + 4] = 18.0;
    home[hn * MB_INST + 6] = 1.15;
    home[hn * MB_INST + 7] = 1.2;
    home[hn * MB_INST + 11] = 0.404;
    home[hn * MB_INST + 12] = 0.25;
    home[hn * MB_INST + 13] = 10.0;
    home[hn * MB_INST + 14] = -1.0;
    home[hn * MB_INST + 21] = 20.0;
    home[hn * MB_INST + 22] = 0.06;
    hn++;
    rect_at(home + hn * MB_INST, 8, 240, 134, 48, 6, 1.0, 1.0, 1.0, -2, 150.0, 300.0);
    home[hn * MB_INST + 4] = 24.0;
    home[hn * MB_INST + 6] = 1.15;
    home[hn * MB_INST + 7] = 1.2;
    home[hn * MB_INST + 11] = 0.404;
    home[hn * MB_INST + 12] = 0.25;
    home[hn * MB_INST + 13] = 10.0;
    home[hn * MB_INST + 14] = -1.0;
    home[hn * MB_INST + 21] = 20.0;
    home[hn * MB_INST + 22] = 0.06;
    hn++;

    glass_forget();
    gl_adaptive_reset();
    lookahead_force_off = 1;
    reset_counters(test_fb);
    gl_present(home, hn, 0.95, 0.95, 0.96);
    int ref_resolves = target_fb_resolves;
    int ref_blits = fb_blits;
    unsigned char *h_ref = pixels_of_fb(test_fb);

    glass_forget();
    gl_adaptive_reset();
    lookahead_force_off = 0;
    lookahead_batched = 0;
    reset_counters(test_fb);
    gl_present(home, hn, 0.95, 0.95, 0.96);
    int opt_resolves = target_fb_resolves;
    int opt_blits = fb_blits;
    unsigned char *h_opt = pixels_of_fb(test_fb);
    CHECK(memcmp(h_ref, h_opt, px_bytes) == 0);
    CHECK(lookahead_batched == 1);
    CHECK(opt_resolves < ref_resolves);
    CHECK(opt_blits == 3);
    printf("gles_render_test: 2-glass scene resolves=%d->%d blits=%d->%d\n", ref_resolves, opt_resolves, ref_blits,
           opt_blits);
    free(h_ref);
    free(h_opt);
  }

  // 4a) Intervening merged-liquid group (kind == 6, merge > 0) spanning across a later glass rect MUST block lookahead
  //     by region (its chain off); with the chain, it is drawn under the later capture in lv[0], the same to the byte.
  SEG(block_merged) {
    float merged[12 * MB_INST];
    int mn = 0;
    rect_at(merged + mn * MB_INST, 0, 0, 150, 300, 0, 0.3, 0.5, 0.7, 0, 150.0, 300.0);
    mn++;
    rect_at(merged + mn * MB_INST, 20, 10, 40, 30, 6, 1.0, 0.4, 0.2, -1, 150.0, 300.0);
    merged[mn * MB_INST + 4] = 10.0;
    merged[mn * MB_INST + 6] = 1.1;
    merged[mn * MB_INST + 7] = 1.2;
    merged[mn * MB_INST + 11] = 0.45;
    merged[mn * MB_INST + 21] = 12.0;
    merged[mn * MB_INST + 23] = 8.0;
    mn++;
    rect_at(merged + mn * MB_INST, 80, 230, 40, 30, 6, 1.0, 0.4, 0.2, -1, 150.0, 300.0);
    merged[mn * MB_INST + 4] = 10.0;
    merged[mn * MB_INST + 6] = 1.1;
    merged[mn * MB_INST + 7] = 1.2;
    merged[mn * MB_INST + 11] = 0.45;
    merged[mn * MB_INST + 21] = 12.0;
    merged[mn * MB_INST + 23] = 8.0;
    mn++;
    rect_at(merged + mn * MB_INST, 40, 110, 60, 40, 6, 0.2, 0.8, 1.0, -2, 150.0, 300.0);
    merged[mn * MB_INST + 4] = 12.0;
    merged[mn * MB_INST + 6] = 1.1;
    merged[mn * MB_INST + 7] = 1.2;
    merged[mn * MB_INST + 11] = 0.404;
    merged[mn * MB_INST + 14] = -1.0;
    merged[mn * MB_INST + 21] = 14.0;
    mn++;

    glass_forget();
    gl_adaptive_reset();
    lookahead_force_off = 1;
    gl_present(merged, mn, 0.2, 0.2, 0.25);
    unsigned char *m_ref = pixels_of_fb(test_fb);
    glass_forget();
    gl_adaptive_reset();
    lookahead_force_off = 0;
    lookahead_chain_off = 1;
    lookahead_batched = 0;
    gl_present(merged, mn, 0.2, 0.2, 0.25);
    unsigned char *m_opt = pixels_of_fb(test_fb);
    CHECK(memcmp(m_ref, m_opt, px_bytes) == 0);
    CHECK(lookahead_batched == 0);
    glass_forget();
    gl_adaptive_reset();
    lookahead_chain_off = 0;
    lookahead_batched = 0;
    lookahead_chained = 0;
    gl_present(merged, mn, 0.2, 0.2, 0.25);
    unsigned char *m_chain = pixels_of_fb(test_fb);
    CHECK(memcmp(m_ref, m_chain, px_bytes) == 0);
    CHECK(lookahead_batched == 1 && lookahead_chained == 1);
    free(m_chain);
    free(m_ref);
    free(m_opt);
  }

  // 4b) Intervening kind-8 foreground lens overlapping a later glass rect MUST block lookahead.
  SEG(block_lens) {
    float lens_sc[10 * MB_INST];
    int ln = 0;
    rect_at(lens_sc + ln * MB_INST, 0, 0, 150, 300, 0, 0.2, 0.3, 0.4, 0, 150.0, 300.0);
    ln++;
    rect_at(lens_sc + ln * MB_INST, 8, 4, 134, 36, 6, 1.0, 1.0, 1.0, -1, 150.0, 300.0);
    lens_sc[ln * MB_INST + 4] = 18.0;
    lens_sc[ln * MB_INST + 6] = 1.1;
    lens_sc[ln * MB_INST + 7] = 1.2;
    lens_sc[ln * MB_INST + 11] = 0.404;
    lens_sc[ln * MB_INST + 14] = -1.0;
    lens_sc[ln * MB_INST + 21] = 16.0;
    ln++;
    rect_at(lens_sc + ln * MB_INST, 20, 220, 100, 50, 8, 1.0, 1.0, 1.0, 0, 150.0, 300.0);
    lens_sc[ln * MB_INST + 4] = 16.0;
    lens_sc[ln * MB_INST + 7] = 1.0;
    lens_sc[ln * MB_INST + 11] = 1.0;
    lens_sc[ln * MB_INST + 12] = 1.0;
    lens_sc[ln * MB_INST + 13] = 8.0;
    lens_sc[ln * MB_INST + 14] = 10.0;
    ln++;
    rect_at(lens_sc + ln * MB_INST, 30, 230, 80, 30, 0, 0.95, 0.2, 0.2, 0, 150.0, 300.0);
    ln++;
    rect_at(lens_sc + ln * MB_INST, 12, 240, 126, 40, 6, 1.0, 1.0, 1.0, -2, 150.0, 300.0);
    lens_sc[ln * MB_INST + 4] = 18.0;
    lens_sc[ln * MB_INST + 6] = 1.1;
    lens_sc[ln * MB_INST + 7] = 1.2;
    lens_sc[ln * MB_INST + 11] = 0.404;
    lens_sc[ln * MB_INST + 14] = -1.0;
    lens_sc[ln * MB_INST + 21] = 16.0;
    ln++;

    glass_forget();
    gl_adaptive_reset();
    lookahead_force_off = 1;
    gl_present(lens_sc, ln, 0.2, 0.2, 0.25);
    unsigned char *l_ref = pixels_of_fb(test_fb);
    glass_forget();
    gl_adaptive_reset();
    lookahead_force_off = 0;
    lookahead_batched = 0;
    gl_present(lens_sc, ln, 0.2, 0.2, 0.25);
    unsigned char *l_opt = pixels_of_fb(test_fb);
    CHECK(memcmp(l_ref, l_opt, px_bytes) == 0);
    CHECK(lookahead_batched == 0);
    free(l_ref);
    free(l_opt);
  }

  // 4c) Intervening rotated rect overlapping a later glass rect MUST block lookahead.
  SEG(block_rotated) {
    float rot_sc[8 * MB_INST];
    int rn = 0;
    rect_at(rot_sc + rn * MB_INST, 0, 0, 150, 300, 0, 0.2, 0.3, 0.4, 0, 150.0, 300.0);
    rn++;
    rect_at(rot_sc + rn * MB_INST, 8, 4, 134, 36, 6, 1.0, 1.0, 1.0, -1, 150.0, 300.0);
    rot_sc[rn * MB_INST + 4] = 16.0;
    rot_sc[rn * MB_INST + 6] = 1.1;
    rot_sc[rn * MB_INST + 7] = 1.2;
    rot_sc[rn * MB_INST + 11] = 0.404;
    rot_sc[rn * MB_INST + 14] = -1.0;
    rot_sc[rn * MB_INST + 21] = 14.0;
    rn++;
    // Rotated rect whose unrotated box is y=180..210, rotated 45 deg around (75, 225) so it swings into y=240..280.
    rect_at(rot_sc + rn * MB_INST, 20, 180, 110, 30, 0, 0.9, 0.2, 0.2, 0, 150.0, 300.0);
    rot_sc[rn * MB_INST + 32] = 0.78539816339;
    rot_sc[rn * MB_INST + 33] = 75.0;
    rot_sc[rn * MB_INST + 34] = 225.0;
    rn++;
    rect_at(rot_sc + rn * MB_INST, 12, 240, 126, 40, 6, 1.0, 1.0, 1.0, -2, 150.0, 300.0);
    rot_sc[rn * MB_INST + 4] = 16.0;
    rot_sc[rn * MB_INST + 6] = 1.1;
    rot_sc[rn * MB_INST + 7] = 1.2;
    rot_sc[rn * MB_INST + 11] = 0.404;
    rot_sc[rn * MB_INST + 14] = -1.0;
    rot_sc[rn * MB_INST + 21] = 14.0;
    rn++;

    glass_forget();
    gl_adaptive_reset();
    lookahead_force_off = 1;
    gl_present(rot_sc, rn, 0.2, 0.2, 0.25);
    unsigned char *r_ref = pixels_of_fb(test_fb);
    glass_forget();
    gl_adaptive_reset();
    lookahead_force_off = 0;
    lookahead_batched = 0;
    gl_present(rot_sc, rn, 0.2, 0.2, 0.25);
    unsigned char *r_opt = pixels_of_fb(test_fb);
    CHECK(memcmp(r_ref, r_opt, px_bytes) == 0);
    CHECK(lookahead_batched == 0);
    free(r_ref);
    free(r_opt);
  }

  // 4e) The lookahead chain (capture, gles_render.h): glass whose captures frosted or liquid glass drawn since reaches
  //     (a capsule over a scroll edge's progressive blur, reaching past its edge; a composer under a capsule over the
  //     foot's blur) captured off target_fb, that glass drawn under them in lv[0]: target_fb resolved once a frame,
  //     every frame (light and dark, scrolled, adaptive state carried frame to frame) the same to the byte as drawn
  //     with no lookahead at all; words between a blur and its capsule drawn in the chain too (the same frames); a
  //     part drawn again (cut) as fresh; no feedback loop, no GL error.
  SEG(lookahead_chain) {
    enum { CH_FRAMES = 4 };
    static float csc[64 * MB_INST];
    // (each pass turns the tiler off or on as it compares; what the other tests run with is put back after)
    const int saved_sim = sim_sticky_discard;
    for (int words = 0; words < 2; words++) {
      for (int dark = 0; dark < 2; dark++) {
        unsigned char *ref[CH_FRAMES];
        int ref_resolves = 0;
        for (int pass = 0; pass < 4; pass++) {
          // (0: no lookahead, the frames kept; 1: the chain off; 2: on; 3: on, on a tiler whose discards outlast a
          // copy: sim_sticky_discard)
          glass_forget();
          gl_adaptive_reset();
          lookahead_force_off = pass == 0;
          lookahead_chain_off = pass == 1;
          sim_sticky_discard = pass == 3;
          sim_discarded_n = 0;
          lookahead_chained = 0;
          int resolves = 0, same = 1;
          for (int fi = 0; fi < CH_FRAMES; fi++) {
            int cn = chain_scene(csc, fi * 7.5, dark, words);
            reset_counters(test_fb);
            gl_present(csc, cn, dark ? 0.05 : 0.97, dark ? 0.05 : 0.97, dark ? 0.06 : 0.98);
            resolves += target_fb_resolves;
            unsigned char *px = pixels_of_fb(test_fb);
            if (pass == 0) {
              ref[fi] = px;
            } else {
              same &= memcmp(ref[fi], px, px_bytes) == 0;
              free(px);
            }
          }
          sim_sticky_discard = saved_sim;
          sim_discarded_n = 0;
          if (pass == 0) ref_resolves = resolves;
          CHECK(same);
          if (pass >= 2) {
            // (the top capsule and the frosted panel over the top blur, the words between drawn with it, the foot's
            // capsule over the foot's blur, the composer over that capsule and blur, a capture each a frame,
            // target_fb resolved once)
            CHECK(lookahead_chained == CH_FRAMES * 4);
            CHECK(resolves == CH_FRAMES);
            printf("gles_render_test: lookahead_chain words=%d dark=%d sticky_discard=%d resolves=%d->%d chained=%d\n",
                   words, dark, pass == 3, ref_resolves, resolves, lookahead_chained);
          } else if (pass == 1) {
            CHECK(lookahead_chained == 0);
          }
        }
        // a part drawn again: the top capsule's icon and the composer's middle (cut: chained within it, 4f'), as fresh
        int cn = chain_scene(csc, (CH_FRAMES - 1) * 7.5, dark, words);
        csc[(cn - 6) * MB_INST + 8] = 0.6f;
        gl_dirty_add(28, 42, 14, 14);
        gl_dirty_add(40, 262, 40, 20);
        gl_present(csc, cn, dark ? 0.05 : 0.97, dark ? 0.05 : 0.97, dark ? 0.06 : 0.98);
        CHECK(surface_as_fresh(test_fb));
        for (int fi = 0; fi < CH_FRAMES; fi++) free(ref[fi]);
      }
    }
    // A capture as large as lv[0] (a frosted sheet over the whole window, over the top blur): its copy fills the
    // level, still nothing discarded before it (a tiler carries a discard across the blit into the pass the chain
    // draws in), the frame the same to the byte.
    {
      // (the page's rows, the top blur, then the sheet: nothing but the blur between)
      int sn = 0;
      for (int i = 0; i < 10; i++)
        rect_at(csc + sn++ * MB_INST, 8, 4 + i * 30.0, 130 - (i % 3) * 20, 22, 0, 0.2 + 0.07 * (i % 4), 0.5,
                0.85 - 0.06 * (i % 5), 0, 150.0, 300.0);
      chain_progressive_at(csc + sn++ * MB_INST, 0, 50, 1, -20, 0);
      float *sh = csc + (size_t)sn++ * MB_INST;
      rect_at(sh, 0, 0, 150, 300, 5, 0.98, 0.98, 0.98, -30, 150.0, 300.0);
      sh[6] = 1.4;
      sh[7] = 10.0;
      sh[11] = 0.3;
      sh[15] = 1.0;
      unsigned char *px[3];
      for (int pass = 0; pass < 3; pass++) {
        glass_forget();
        gl_adaptive_reset();
        lookahead_force_off = pass == 0;
        sim_sticky_discard = pass == 2;
        sim_discarded_n = 0;
        lookahead_chained = 0;
        gl_present(csc, sn, 0.97, 0.97, 0.98);
        px[pass] = pixels_of_fb(test_fb);
      }
      sim_sticky_discard = saved_sim;
      sim_discarded_n = 0;
      CHECK(memcmp(px[0], px[1], px_bytes) == 0 && memcmp(px[0], px[2], px_bytes) == 0);
      CHECK(lookahead_chained == 1 && lv[0].w == fb_w && lv[0].h == fb_h);
      for (int i = 0; i < 3; i++) free(px[i]);
    }
    // Two frosted sheets in one frame, the first's capture (its blur's reach) as large as lv[0], not chained, the second
    // over the whole window and over the first, chained: the first copy into the shared lv[0] is never discarded
    // before it either, or a tiler carries that discard across both copies into the chain's scissored draws (the
    // second sheet over a level of what the tiles last held). With a progressive blur under them, a liquid capsule
    // over them, both, or neither: the frame the same to the byte as with no lookahead, on a tiler.
    for (int variant = 0; variant < 4; variant++) {
      int sn = 0;
      for (int i = 0; i < 10; i++)
        rect_at(csc + sn++ * MB_INST, 8, 4 + i * 30.0, 130 - (i % 3) * 20, 22, 0, 0.2 + 0.07 * (i % 4), 0.5,
                0.85 - 0.06 * (i % 5), 0, 150.0, 300.0);
      if (variant & 1) chain_progressive_at(csc + sn++ * MB_INST, 0, 50, 1, -20, 0);
      for (int s = 0; s < 2; s++) {
        float *sh = csc + (size_t)sn++ * MB_INST;
        if (s == 0) rect_at(sh, 16, 16, 118, 268, 5, 0.98, 0.98, 0.98, -31, 150.0, 300.0);
        else rect_at(sh, 0, 0, 150, 300, 5, 0.97, 0.97, 0.98, -32, 150.0, 300.0);
        sh[6] = 1.4;
        sh[7] = 18.0;
        sh[11] = 0.3;
        sh[15] = 1.0;
      }
      if (variant & 2) liquid_at(csc + sn++ * MB_INST, 40, 120, 70, 36, 18, -33, 150.0, 300.0, 0);
      unsigned char *px[2];
      int chained = 0, scissored_draws = sticky_discard_scissored_draws;
      for (int pass = 0; pass < 2; pass++) {
        glass_forget();
        gl_adaptive_reset();
        lookahead_force_off = pass == 0;
        sim_sticky_discard = pass == 1;
        sim_discarded_n = 0;
        lookahead_chained = 0;
        gl_present(csc, sn, 0.97, 0.97, 0.98);
        px[pass] = pixels_of_fb(test_fb);
        if (pass == 1) chained = lookahead_chained;
      }
      sim_sticky_discard = saved_sim;
      sim_discarded_n = 0;
      scissored_draws = sticky_discard_scissored_draws - scissored_draws;
      size_t changed = 0;
      for (size_t i = 0; i < px_bytes; i += 4) changed += memcmp(px[0] + i, px[1] + i, 4) != 0;
      printf("gles_render_test: lookahead_chain two_sheets variant=%d chained=%d sticky=%d changed=%zu/%zu\n", variant,
             chained, scissored_draws, changed, px_bytes / 4);
      CHECK(chained > 0 && lv[0].w == fb_w && lv[0].h == fb_h);
      CHECK(scissored_draws == 0);
      CHECK(changed == 0);
      CHECK(glGetError() == GL_NO_ERROR);
      for (int i = 0; i < 2; i++) free(px[i]);
    }
    CHECK(chain_lv0_discards == 0);
    lookahead_force_off = 0;
    lookahead_chain_off = 0;
    CHECK(feedback_loops == 0);
    CHECK(glGetError() == GL_NO_ERROR);
  }

  // 4f) The lookahead chain with what is not glass (chain_plan's runs): a capsule's shadow, its inked icon, a mark, one
  //     turned, a jump capsule's shadow and arrow, words on a composer, drawn into lv[0] with the glass between as the
  //     frame draws them, so the captures that reach them are made off target_fb too: target_fb resolved once a frame,
  //     every frame (light and dark, scrolled, adaptive state carried on) the same to the byte as with no lookahead,
  //     on a tiler whose discards outlast a copy too; and each of what keeps a capture out of the chain (a later
  //     adaptive state the ink can read, an image with no texture yet, bare adaptive words, a lens, a blur layer, more
  //     runs than a chain holds) leaves it out, the frames still the same.
  SEG(plain_chain) {
    enum { PC_FRAMES = 3 };
    static float psc[256 * MB_INST];
    const int saved_sim = sim_sticky_discard;
    int chained_whole = 0;
    for (int variant = 0; variant <= 7; variant++) {
      // (dark too where the chain is drawn; what keeps a capture out is the same in either)
      for (int dark = 0; dark < (variant == 0 || variant == 7 ? 2 : 1); dark++) {
        unsigned char *ref[PC_FRAMES];
        gl_batch_split_kinds = variant == 6;
        for (int pass = 0; pass < 3; pass++) {
          // (0: no lookahead; 1: the chain on; 2: on, on a tiler whose discards outlast a copy)
          glass_forget();
          gl_adaptive_reset();
          lookahead_force_off = pass == 0;
          lookahead_chain_off = 0;
          sim_sticky_discard = pass == 2;
          sim_discarded_n = 0;
          lookahead_chained = 0;
          lookahead_chain_runs = 0;
          lookahead_chain_more = 0;
          lookahead_chain_bands = 0;
          int resolves = 0, same = 1;
          for (int fi = 0; fi < PC_FRAMES; fi++) {
            int pn = plain_chain_scene(psc, fi * 5.5, dark, variant);
            reset_counters(test_fb);
            gl_present(psc, pn, dark ? 0.05 : 0.97, dark ? 0.05 : 0.97, dark ? 0.06 : 0.98);
            resolves += target_fb_resolves;
            unsigned char *px = pixels_of_fb(test_fb);
            if (pass == 0) {
              ref[fi] = px;
            } else {
              same &= memcmp(ref[fi], px, px_bytes) == 0;
              free(px);
            }
          }
          sim_sticky_discard = saved_sim;
          sim_discarded_n = 0;
          CHECK(same);
          if (pass == 1 && variant == 0) {
            // (the second capsule's capture and the composer's, their shadows, icons, marks, sheet (in strips) and
            // words drawn under them in lv[0]: target_fb resolved once a frame)
            chained_whole = lookahead_chained;
            CHECK(lookahead_chain_runs >= PC_FRAMES * 4);
            CHECK(lookahead_chain_bands >= PC_FRAMES);
            CHECK(resolves == PC_FRAMES);
          } else if (pass == 1 && variant == 7) {
            // (the first capsule's id again after its icon: drawn in the chain with its capture)
            CHECK(lookahead_chained == chained_whole && lookahead_chain_more >= PC_FRAMES);
            CHECK(resolves == PC_FRAMES);
          } else if (pass == 1) {
            // (the second capsule's capture left out)
            CHECK(lookahead_chained < chained_whole);
          }
          if (pass == 1)
            printf("gles_render_test: plain_chain variant=%d dark=%d chained=%d runs=%d more=%d bands=%d resolves=%d\n",
                   variant, dark, lookahead_chained, lookahead_chain_runs, lookahead_chain_more, lookahead_chain_bands,
                   resolves);
        }
        for (int fi = 0; fi < PC_FRAMES; fi++) free(ref[fi]);
      }
    }
    gl_batch_split_kinds = 0;
    lookahead_force_off = 0;
    CHECK(chain_lv0_discards == 0);
    CHECK(feedback_loops == 0);
    CHECK(glGetError() == GL_NO_ERROR);
  }

  // 4f') The lookahead chain in a part drawn again (cut_on): a row under the top bar recoloured, the part closed over
  //      the captures it reaches (the top blur's, both capsules'), the first capsule's capture (its shadow over the
  //      blur) and the second's (the first capsule, its shadow, inked icon and marks) chained off
  //      target_fb within the part: fewer passes over target_fb, the whole surface (in the part and out of it) the same
  //      to the byte as with the chain off. And a part said whose edge crosses the second capsule's capture
  //      (damage_close_off: not closed over it; that capsule frosted with a wide blur, cut_chain_scene), out of which
  //      target_fb holds the frame before (that capsule and the top blur drawn there already): the chain drawn within
  //      the part alone (chain_draw_into_lv0), nothing drawn twice out of it, the frame and both captures (their slots
  //      read back) the same to the byte too.
  SEG(cut_chain) {
    static float qsc[256 * MB_INST];
    const int saved_sim = sim_sticky_discard;
    for (int crossing = 0; crossing < 3; crossing++) {
      for (int dark = 0; dark < 2; dark++) {
        unsigned char *px[3];
        int chained[3], batched[3], resolves[3], bands[3];
        uint64_t blur21[3], blur22[3];
        for (int mode = 0; mode < 3; mode++) {
          // (0: the chain off; 1: on; 2: on, on a tiler whose discards outlast a copy)
          glass_forget();
          gl_adaptive_reset();
          lookahead_force_off = 0;
          lookahead_chain_off = mode == 0;
          sim_sticky_discard = mode == 2;
          sim_discarded_n = 0;
          int qn = cut_chain_scene(qsc, dark, crossing);
          gl_dirty_add(0, 0, -1, -1);
          gl_present(qsc, qn, dark ? 0.05 : 0.97, dark ? 0.05 : 0.97, dark ? 0.06 : 0.98);
          // (the same again, told in part: drawn whole into the canvas, which the next frame is drawn in part over)
          gl_dirty_add(0, 0, 1, 1);
          gl_present(qsc, qn, dark ? 0.05 : 0.97, dark ? 0.05 : 0.97, dark ? 0.06 : 0.98);
          CHECK(canvas_ok && canvas_fb);
          // (the second row, y 32..52 under both capsules, recoloured)
          qn = cut_chain_scene(qsc, dark, crossing);
          qsc[2 * MB_INST + 8] = 0.95f;
          qsc[2 * MB_INST + 9] = 0.35f;
          damage_close_off = crossing > 0;
          if (crossing == 1) gl_dirty_add(0, 0, 80, 70);
          else if (crossing == 2) gl_dirty_add(0, 0, 80, 140);
          else gl_dirty_add(14, 32, 110, 20);
          reset_counters(canvas_fb);
          lookahead_chained = lookahead_batched = lookahead_chain_bands = 0;
          gl_present(qsc, qn, dark ? 0.05 : 0.97, dark ? 0.05 : 0.97, dark ? 0.06 : 0.98);
          damage_close_off = 0;
          chained[mode] = lookahead_chained;
          batched[mode] = lookahead_batched;
          bands[mode] = lookahead_chain_bands;
          resolves[mode] = target_fb_resolves;
          px[mode] = pixels_of_fb(test_fb);
          blur21[mode] = slot_blur_hash(-21);
          blur22[mode] = slot_blur_hash(-22);
        }
        sim_sticky_discard = saved_sim;
        sim_discarded_n = 0;
        int md1 = max_pixel_diff(px[0], px[1], px_bytes), md2 = max_pixel_diff(px[0], px[2], px_bytes);
        printf("gles_render_test: cut_chain crossing=%d dark=%d chained=%d->%d batched=%d->%d bands=%d resolves=%d->%d "
               "max_diff=%d,%d\n",
               crossing, dark, chained[0], chained[1], batched[0], batched[1], bands[1], resolves[0], resolves[1], md1,
               md2);
        CHECK(chained[0] == 0);
        CHECK(chained[1] > 0 && batched[1] > 0 && chained[2] == chained[1]);
        CHECK(resolves[1] < resolves[0]);
        CHECK(md1 == 0 && md2 == 0);
        // (the captures chained the same to the byte as made in draw order, out of the part too: what is kept of
        // them as good)
        CHECK(blur21[0] != 0 && blur21[1] == blur21[0] && blur21[2] == blur21[0]);
        CHECK(blur22[0] != 0 && blur22[1] == blur22[0] && blur22[2] == blur22[0]);
        for (int i = 0; i < 3; i++) free(px[i]);
      }
    }
    lookahead_chain_off = 0;
    CHECK(chain_lv0_discards == 0);
    CHECK(feedback_loops == 0);
    CHECK(glGetError() == GL_NO_ERROR);
  }

  // 4f'') A phone's chat scrolled under its bars drawn in parts (the rows under the top bar and under the composer
  //       recoloured, the scroll bar moved: three parts, the bar's track cut where it reaches into the bands so that none
  //       meets another, each glass's capture in one):
  //       the parts drawn at once (rects_synced), the top capsule's capture made off target_fb with the composer's
  //       (its shadow and the sheet, in strips, drawn under it in lv[0] within its part): target_fb left once rather
  //       than twice, the surface and both captures the same to the byte as the parts drawn one after another
  //       (rects_sync_off), with the chain off, on a tiler, and as the frame drawn whole. The same with the bar's track
  //       told before the bands (the wide part second: cut all the same, rects_part_disjoint).
  SEG(parts_chain) {
    static float psc2[64 * MB_INST];
    const int saved_sim = sim_sticky_discard;
    for (int v = 0; v < 4; v++) {
      int dark = v & 1, bar_first = v >> 1;
      unsigned char *px[4];
      int chained[4], batched[4], resolves[4], bands[4], synced[4];
      uint64_t blur1[4], blur2[4];
      int fresh = 0;
      for (int mode = 0; mode < 4; mode++) {
        // (0: each part on its own; 1: at once, the chain off; 2: at once; 3: at once, on a tiler whose discards
        // outlast a copy)
        glass_forget();
        gl_adaptive_reset();
        lookahead_force_off = 0;
        rects_sync_off = mode == 0;
        lookahead_chain_off = mode == 1;
        sim_sticky_discard = mode == 3;
        sim_discarded_n = 0;
        int pn = parts_scene(psc2, dark, 0.3, 120.0);
        gl_dirty_add(0, 0, -1, -1);
        gl_present(psc2, pn, dark ? 0.05 : 0.97, dark ? 0.05 : 0.97, dark ? 0.06 : 0.98);
        gl_dirty_add(0, 0, 1, 1);
        gl_present(psc2, pn, dark ? 0.05 : 0.97, dark ? 0.05 : 0.97, dark ? 0.06 : 0.98);
        CHECK(canvas_ok && canvas_fb);
        pn = parts_scene(psc2, dark, 0.8, 128.0);
        // (the scroll bar's track, reaching into both bands: cut off where it meets them, rects_part_disjoint)
        if (bar_first) gl_dirty_add(146, 40, 3, 230);
        gl_dirty_add(6, 29, 120, 20);
        gl_dirty_add(6, 254, 120, 20);
        if (!bar_first) gl_dirty_add(146, 40, 3, 230);
        reset_counters(canvas_fb);
        lookahead_chained = lookahead_batched = lookahead_chain_bands = rects_synced = 0;
        gl_present(psc2, pn, dark ? 0.05 : 0.97, dark ? 0.05 : 0.97, dark ? 0.06 : 0.98);
        chained[mode] = lookahead_chained;
        batched[mode] = lookahead_batched;
        bands[mode] = lookahead_chain_bands;
        synced[mode] = rects_synced;
        resolves[mode] = target_fb_resolves;
        px[mode] = pixels_of_fb(test_fb);
        blur1[mode] = slot_blur_hash(-1);
        blur2[mode] = slot_blur_hash(-2);
        if (mode == 2) fresh = surface_as_fresh(test_fb);
      }
      rects_sync_off = 0;
      lookahead_chain_off = 0;
      sim_sticky_discard = saved_sim;
      sim_discarded_n = 0;
      int md[4] = {0, 0, 0, 0};
      for (int mode = 1; mode < 4; mode++) md[mode] = max_pixel_diff(px[0], px[mode], px_bytes);
      printf("gles_render_test: parts_chain dark=%d bar_first=%d synced=%d,%d,%d,%d chained=%d,%d,%d batched=%d,%d,%d bands=%d "
             "resolves=%d,%d,%d,%d max_diff=%d,%d,%d fresh=%d\n",
             dark, bar_first, synced[0], synced[1], synced[2], synced[3], chained[0], chained[1], chained[2], batched[0],
             batched[1], batched[2], bands[2], resolves[0], resolves[1], resolves[2], resolves[3], md[1], md[2], md[3],
             fresh);
      CHECK(synced[0] == 0 && synced[1] == 1 && synced[2] == 1 && synced[3] == 1);
      CHECK(chained[0] == 0 && chained[1] == 0);
      CHECK(chained[2] > 0 && batched[2] > 0 && bands[2] > 0 && chained[3] == chained[2]);
      CHECK(resolves[2] < resolves[0] && resolves[2] < resolves[1] && resolves[3] == resolves[2]);
      CHECK(md[1] == 0 && md[2] == 0 && md[3] == 0);
      CHECK(fresh);
      for (int mode = 1; mode < 4; mode++) CHECK(blur1[mode] == blur1[0] && blur2[mode] == blur2[0]);
      CHECK(blur1[0] != 0 && blur2[0] != 0);
      for (int i = 0; i < 4; i++) free(px[i]);
    }
    CHECK(chain_lv0_discards == 0);
    CHECK(feedback_loops == 0);
    CHECK(glGetError() == GL_NO_ERROR);
  }

  // 4f''') A content lens (kind 8: a bottom bar's glass capsule) in a chat drawn in parts as 4f''' (the rows under the
  //         top bar and under the composer recoloured, the scroll bar moved: three parts): the parts drawn at once all
  //         the same (rects_synced), the lens drawn into its levels and blurred once, put into each part it reaches
  //         alone (lens_parts); the surface and both captures the same to the byte as the parts drawn one after
  //         another (rects_sync_off), and the surface as the frame drawn whole. Out of every part (0), across two (1),
  //         turned (2), with adaptive ink after it in a third (3). The render passes (as gs counts them) fewer.
  SEG(lens_parts) {
    static float lsc[64 * MB_INST];
    for (int v = 0; v < 4; v++) {
      int dark = v & 1;
      unsigned char *px[2];
      int synced[2], passes[2], pass1[2], tpasses[2], posts[2];
      uint64_t blur1[2], blur2[2];
      int fresh = 0;
      for (int mode = 0; mode < 2; mode++) {
        // (0: each part on its own; 1: at once)
        glass_forget();
        gl_adaptive_reset();
        lookahead_force_off = 0;
        rects_sync_off = mode == 0;
        int pn = lens_parts_scene(lsc, dark, 0.3, 120.0, v);
        gl_dirty_add(0, 0, -1, -1);
        gl_present(lsc, pn, dark ? 0.05 : 0.97, dark ? 0.05 : 0.97, dark ? 0.06 : 0.98);
        gl_dirty_add(0, 0, 1, 1);
        gl_present(lsc, pn, dark ? 0.05 : 0.97, dark ? 0.05 : 0.97, dark ? 0.06 : 0.98);
        CHECK(canvas_ok && canvas_fb);
        pn = lens_parts_scene(lsc, dark, 0.8, 128.0, v);
        gl_dirty_add(6, 29, 120, 20);
        gl_dirty_add(6, 254, 120, 20);
        gl_dirty_add(146, 40, 3, 230);
        chat_stats st;
        int b0 = blurs_made;
        chat_stats_begin(canvas_fb);
        rects_synced = 0;
        bind_log_n = 0;
        bind_log_on = 1;
        gl_present(lsc, pn, dark ? 0.05 : 0.97, dark ? 0.05 : 0.97, dark ? 0.06 : 0.98);
        bind_log_on = 0;
        chat_stats_end(&st, 1, b0, 0.0);
        synced[mode] = rects_synced;
        passes[mode] = bind_log_stage_passes(&pass1[mode]);
        tpasses[mode] = 0;
        for (int c = 0; c < PC_N; c++)
          for (int o = 0; o < PO_N; o++) tpasses[mode] += st.ops[c][o];
        posts[mode] = st.post_draws[PC_OTHER];
        px[mode] = pixels_of_fb(test_fb);
        blur1[mode] = slot_blur_hash(-1);
        blur2[mode] = slot_blur_hash(-2);
        if (mode == 1) fresh = surface_as_fresh(test_fb);
      }
      rects_sync_off = 0;
      int md = max_pixel_diff(px[0], px[1], px_bytes);
      printf("gles_render_test: lens_parts variant=%d synced=%d,%d gs_passes=%d->%d (-%d, -%.1f%%) fb_passes=%d->%d "
             "lens_pass1=%d->%d lens_posts=%d->%d max_diff=%d fresh=%d\n",
             v, synced[0], synced[1], passes[0], passes[1], passes[0] - passes[1],
             passes[0] > 0 ? 100.0 * (passes[0] - passes[1]) / passes[0] : 0.0, tpasses[0], tpasses[1], pass1[0],
             pass1[1], posts[0], posts[1], md, fresh);
      CHECK(synced[0] == 0 && synced[1] == 1);
      CHECK(md == 0);
      CHECK(fresh);
      CHECK(blur1[1] == blur1[0] && blur2[1] == blur2[0]);
      CHECK(blur1[0] != 0 && blur2[0] != 0);
      CHECK(passes[1] < passes[0] && tpasses[1] < tpasses[0]);
      // (the lens out of every part: not drawn either way; else drawn once at once, once a part it reaches on its own)
      if (v == 0) CHECK(pass1[0] == 0 && pass1[1] == 0);
      else CHECK(pass1[1] == 1 && pass1[0] == (v == 1 ? 2 : 3) && posts[1] * pass1[0] == posts[0]);
      for (int i = 0; i < 2; i++) free(px[i]);
    }
    CHECK(feedback_loops == 0);
    CHECK(glGetError() == GL_NO_ERROR);
  }

  // 4g) Glass none of whose capture shows (a tab bar moved below the window, its capture's margin alone reaching in:
  //     a capture of the window's foot row blurred for nothing) neither captured nor drawn: no blur, the frame the
  //     same to the byte as without it; but captured where anything reading its capture shows: adaptive ink in the
  //     window after it, its merged group's other capsule in the window, its rim reaching in.
  SEG(unseen_glass) {
    static float usc[64 * MB_INST];
    for (int variant = 0; variant < 4; variant++) {
      unsigned char *px[2];
      int blurs[2];
      for (int with = 0; with < 2; with++) {
        int un = 0;
        for (int i = 0; i < 10; i++)
          rect_at(usc + un++ * MB_INST, 8, 4 + i * 30.0, 130 - (i % 3) * 20, 22, 0, 0.2 + 0.07 * (i % 4), 0.5,
                  0.85 - 0.06 * (i % 5), 0, 150.0, 300.0);
        if (with) {
          // (the tab bar: blur 20, its capture's margin over 60 pt, at y 300 + 12 + `variant` 3's 9 less)
          float *tb = usc + un++ * MB_INST;
          liquid_at(tb, 10, variant == 3 ? 303 : 312, 130, 40, 20, -50, 150.0, 300.0, 0);
          tb[7] = 20.0;
          if (variant == 2) {
            tb[23] = 6.0;
            liquid_at(usc + un++ * MB_INST, 60, 270, 30, 24, 12, -50, 150.0, 300.0, 0);
            usc[(un - 1) * MB_INST + 23] = 6.0;
          }
          if (variant == 1) {
            float *ic = usc + un++ * MB_INST;
            rect_at(ic, 70, 280, 10, 10, 0, 0.1, 0.1, 0.1, 0, 150.0, 300.0);
            ic[21] = 75.0;
            ic[22] = 285.0;
            ic[23] = -10.0;
          }
        } else if (variant == 1) {
          float *ic = usc + un++ * MB_INST;
          rect_at(ic, 70, 280, 10, 10, 0, 0.1, 0.1, 0.1, 0, 150.0, 300.0);
          ic[21] = 75.0;
          ic[22] = 285.0;
          ic[23] = -10.0;
        }
        glass_forget();
        gl_adaptive_reset();
        int b0 = blurs_made;
        gl_present(usc, un, 0.97, 0.97, 0.98);
        blurs[with] = blurs_made - b0;
        px[with] = pixels_of_fb(test_fb);
      }
      if (variant == 0) {
        CHECK(blurs[1] == 0);
        CHECK(memcmp(px[0], px[1], px_bytes) == 0);
      } else {
        CHECK(blurs[1] == 1);
      }
      printf("gles_render_test: unseen_glass variant=%d blurs=%d\n", variant, blurs[1]);
      free(px[0]);
      free(px[1]);
    }
  }

  // 4h) A frame told in parts drawn whole straight onto the surface (gl_parts_whole, a tiler's): no canvas pass, no
  //     copy of it onto the surface, one pass of the surface a frame, its glass shown from the slots as kept (no
  //     capture made anew outside the parts), every frame the same to the byte as its parts drawn onto the canvas.
  SEG(parts_whole) {
    static float wsc[256 * MB_INST];
    int saved_off = offscreen;
    offscreen = 0;
    unsigned char *ref[4];
    for (int whole = 0; whole < 2; whole++) {
      gl_parts_whole = whole;
      glass_forget();
      gl_adaptive_reset();
      canvas_ok = 0;
      int canvas_passes = 0, target_passes = 0, blurs = 0, same = 1;
      for (int fi = 0; fi < 4; fi++) {
        int wn = plain_chain_scene(wsc, 0.0, 0, 0);
        // (a caret blinking in the composer's words: the frames after the first told in that part alone)
        float *caret = wsc + wn++ * MB_INST;
        rect_at(caret, 82, 266, 2, 10, 0, fi % 2 ? 0.0 : 0.2, 0.4, 1.0, 0, 150.0, 300.0);
        if (fi > 0) gl_dirty_add(80, 264, 6, 14);
        chat_stats_begin(test_fb);
        // (each pass counted as the framebuffer it draws into is bound: the surface's first too)
        current_draw_fb = (GLuint)-1;
        int b0 = blurs_made;
        gl_present(wsc, wn, 0.97, 0.97, 0.98);
        chat_stats st;
        chat_stats_end(&st, 1, b0, 0.0);
        if (fi > 0) {
          for (int o = 0; o < PO_N; o++) {
            canvas_passes += st.ops[PC_CANVAS][o];
            target_passes += st.ops[PC_TARGET][o];
          }
          blurs += st.blurs;
        }
        unsigned char *px = pixels_of_fb(test_fb);
        if (!whole) {
          ref[fi] = px;
        } else {
          same &= memcmp(ref[fi], px, px_bytes) == 0;
          free(px);
        }
      }
      CHECK(same);
      if (whole) {
        CHECK(canvas_passes == 0 && target_passes == 3 && canvas_ok == 0);
      } else {
        CHECK(canvas_passes >= 3 && canvas_ok == 1);
      }
      printf("gles_render_test: parts_whole=%d canvas_passes=%d target_passes=%d blurs=%d\n", whole, canvas_passes,
             target_passes, blurs);
    }
    for (int fi = 0; fi < 4; fi++) free(ref[fi]);
    // A capsule still settling (its adaptive state new: eased over frames) gone in a frame told in parts: that frame
    // drawn whole lets go of its state, as a frame told whole does, so nothing is left settling (else the settling
    // frames, gl_adaptive_step, would come again a frame for ever)
    {
      gl_parts_whole = 1;
      glass_forget();
      gl_adaptive_reset();
      canvas_ok = 0;
      float cap[3 * MB_INST];
      rect_at(cap, 0, 0, 150, 300, 0, 0.2, 0.3, 0.6, 0, 150.0, 300.0);
      rect_at(cap + MB_INST, 10, 100, 130, 40, 0, 0.95, 0.9, 0.2, 0, 150.0, 300.0);
      liquid_at(cap + 2 * MB_INST, 30, 104, 60, 30, 15, -60, 150.0, 300.0, 0);
      gl_present(cap, 3, 0.97, 0.97, 0.98);
      // (what is behind it changed: its state eases there over frames)
      rect_at(cap + MB_INST, 10, 100, 130, 40, 0, 0.1, 0.1, 0.12, 0, 150.0, 300.0);
      gl_present(cap, 3, 0.97, 0.97, 0.98);
      int was_settling = gl_adaptive_settling();
      int active = 0;
      for (int i = 0; i < MB_ADAPTIVE_MAX; i++) active += ad_slots[i].active;
      gl_dirty_add(20, 96, 80, 40);
      gl_present(cap, 2, 0.97, 0.97, 0.98);
      int left = 0;
      for (int i = 0; i < MB_ADAPTIVE_MAX; i++) left += ad_slots[i].active;
      CHECK(was_settling && active == 1);
      CHECK(left == 0 && !gl_adaptive_settling());
      printf("gles_render_test: parts_whole settling=%d active=%d -> active=%d settling=%d\n", was_settling, active,
             left, gl_adaptive_settling());
    }
    gl_parts_whole = 0;
    offscreen = saved_off;
  }
  surface_age_test();
  SEG(surface_uncached) surface_uncached_test(dpy, cfg, ctx);

  // 4d) Intervening kind-9 native view cutout overlapping a later glass rect MUST block lookahead.
  SEG(block_native_view) {
    test_under_tid = MB_VIEW_TEX + 1;
    float view_sc[8 * MB_INST];
    int vn = 0;
    rect_at(view_sc + vn * MB_INST, 0, 0, 150, 300, 0, 0.2, 0.3, 0.4, 0, 150.0, 300.0);
    vn++;
    rect_at(view_sc + vn * MB_INST, 8, 4, 134, 36, 6, 1.0, 1.0, 1.0, -1, 150.0, 300.0);
    view_sc[vn * MB_INST + 4] = 16.0;
    view_sc[vn * MB_INST + 6] = 1.1;
    view_sc[vn * MB_INST + 7] = 1.2;
    view_sc[vn * MB_INST + 11] = 0.404;
    view_sc[vn * MB_INST + 14] = -1.0;
    view_sc[vn * MB_INST + 21] = 14.0;
    vn++;
    rect_at(view_sc + vn * MB_INST, 20, 235, 110, 45, 9, 1.0, 1.0, 1.0, (double)test_under_tid, 150.0, 300.0);
    vn++;
    rect_at(view_sc + vn * MB_INST, 12, 240, 126, 40, 6, 1.0, 1.0, 1.0, -2, 150.0, 300.0);
    view_sc[vn * MB_INST + 4] = 16.0;
    view_sc[vn * MB_INST + 6] = 1.1;
    view_sc[vn * MB_INST + 7] = 1.2;
    view_sc[vn * MB_INST + 11] = 0.404;
    view_sc[vn * MB_INST + 14] = -1.0;
    view_sc[vn * MB_INST + 21] = 14.0;
    vn++;

    glass_forget();
    gl_adaptive_reset();
    lookahead_force_off = 1;
    gl_present(view_sc, vn, 0.2, 0.2, 0.25);
    unsigned char *v_ref = pixels_of_fb(test_fb);
    glass_forget();
    gl_adaptive_reset();
    lookahead_force_off = 0;
    lookahead_batched = 0;
    gl_present(view_sc, vn, 0.2, 0.2, 0.25);
    unsigned char *v_opt = pixels_of_fb(test_fb);
    CHECK(memcmp(v_ref, v_opt, px_bytes) == 0);
    CHECK(lookahead_batched == 0);
    free(v_ref);
    free(v_opt);
    test_under_tid = 0;
  }

  // 5) Direct-to-slot blur across raw_copy (k==0, sg<=0.3), contained (kind==5, a[7]<0), and regular blur:
  //    verify zero post-blur slot_fill blits, zero feedback loops, and fresh-render parity.
  SEG(direct_slot_blur) {
    float modes[8 * MB_INST];
    int mn = 0;
    rect_at(modes + mn * MB_INST, 0, 0, 150, 300, 0, 0.35, 0.55, 0.75, 0, 150.0, 300.0);
    mn++;
    rect_at(modes + mn * MB_INST, 10, 10, 130, 80, 0, 0.9, 0.3, 0.2, 0, 150.0, 300.0);
    mn++;
    // raw_copy frosted glass (blur=0 -> k=0, sg=0)
    rect_at(modes + mn * MB_INST, 12, 12, 60, 40, 5, 0.9, 0.9, 0.95, -1, 150.0, 300.0);
    modes[mn * MB_INST + 6] = 1.0;
    modes[mn * MB_INST + 7] = 0.0;
    modes[mn * MB_INST + 11] = 0.25;
    mn++;
    // contained frosted glass (a[7] < 0)
    rect_at(modes + mn * MB_INST, 12, 100, 120, 50, 5, 0.9, 0.9, 0.95, -2, 150.0, 300.0);
    modes[mn * MB_INST + 6] = 1.0;
    modes[mn * MB_INST + 7] = -4.0;
    modes[mn * MB_INST + 11] = 0.3;
    mn++;

    glass_forget();
    gl_adaptive_reset();
    lookahead_force_off = 0;
    reset_counters(test_fb);
    gl_present(modes, mn, 0.2, 0.2, 0.25);
    // Exactly 2 blits (one target_fb->out/lv[0] per glass capture, zero slot_fill blits).
    CHECK(fb_blits == 2);
    CHECK(surface_as_fresh(test_fb));
  }

  // 6) Slot-pinning stress test (> MB_GLASS_SLOTS = 32 groups, mixing 30 liquid glass pills + 4 progressive scrims).
  SEG(slot_pinning) {
    float stress[40 * MB_INST];
    int sn = 0;
    rect_at(stress + sn * MB_INST, 0, 0, 150, 300, 0, 0.25, 0.35, 0.45, 0, 150.0, 300.0);
    sn++;
    for (int g = 0; g < 30; g++) {
      double gx = (g % 5) * 28.0 + 4.0;
      double gy = (g / 5) * 34.0 + 4.0;
      rect_at(stress + sn * MB_INST, gx, gy, 22, 24, 6, 1.0, 1.0, 1.0, -(g + 1), 150.0, 300.0);
      stress[sn * MB_INST + 4] = 8.0;
      stress[sn * MB_INST + 6] = 1.1;
      stress[sn * MB_INST + 7] = 1.2;
      stress[sn * MB_INST + 11] = 0.404;
      stress[sn * MB_INST + 14] = -1.0;
      stress[sn * MB_INST + 21] = 10.0;
      sn++;
    }
    for (int d = 0; d < 4; d++) {
      double dy = 216.0 + d * 20.0;
      rect_at(stress + sn * MB_INST, 0, dy, 150, 18, 5, 0.95, 0.95, 0.96, -(31 + d), 150.0, 300.0);
      stress[sn * MB_INST + 6] = 1.0;
      stress[sn * MB_INST + 7] = 6.0;
      stress[sn * MB_INST + 11] = 0.0;
      stress[sn * MB_INST + 15] = 1.0;
      stress[sn * MB_INST + 22] = -1.0;
      stress[sn * MB_INST + 52] = dy;
      stress[sn * MB_INST + 53] = 12.0;
      sn++;
    }
    glass_forget();
    gl_adaptive_reset();
    lookahead_force_off = 1;
    gl_present(stress, sn, 0.25, 0.35, 0.45);
    unsigned char *st_ref = pixels_of_fb(test_fb);
    glass_forget();
    gl_adaptive_reset();
    lookahead_force_off = 0;
    lookahead_batched = 0;
    gl_present(stress, sn, 0.25, 0.35, 0.45);
    unsigned char *st_opt = pixels_of_fb(test_fb);
    CHECK(lookahead_batched > 0);
    CHECK(memcmp(st_ref, st_opt, px_bytes) == 0);
    CHECK(surface_as_fresh(test_fb));
    free(st_ref);
    free(st_opt);
  }

  // 7) Partial multi-rect redraw (2 disjoint dirty rects, cut_on == 1) + intervening skind-6 ad_barrier.
  SEG(partial_redraw) {
    float bar[12 * MB_INST];
    int bn = 0;
    rect_at(bar + bn * MB_INST, 0, 0, 150, 300, 0, 0.85, 0.88, 0.92, 0, 150.0, 300.0);
    bn++;
    rect_at(bar + bn * MB_INST, 8, 8, 60, 32, 6, 1.0, 1.0, 1.0, -1, 150.0, 300.0);
    bar[bn * MB_INST + 4] = 12.0;
    bar[bn * MB_INST + 6] = 1.1;
    bar[bn * MB_INST + 7] = 1.2;
    bar[bn * MB_INST + 11] = 0.404;
    bar[bn * MB_INST + 14] = -1.0;
    bar[bn * MB_INST + 21] = 14.0;
    bn++;
    rect_at(bar + bn * MB_INST, 20, 100, 100, 40, 0, 0.9, 0.3, 0.2, 0, 150.0, 300.0);
    bn++;
    rect_at(bar + bn * MB_INST, 24, 104, 92, 32, 6, 1.0, 1.0, 1.0, -2, 150.0, 300.0);
    bar[bn * MB_INST + 4] = 12.0;
    bar[bn * MB_INST + 6] = 1.1;
    bar[bn * MB_INST + 7] = 1.2;
    bar[bn * MB_INST + 11] = 0.404;
    bar[bn * MB_INST + 14] = -1.0;
    bar[bn * MB_INST + 21] = 14.0;
    bn++;
    rect_at(bar + bn * MB_INST, 8, 160, 134, 32, 6, 1.0, 1.0, 1.0, -3, 150.0, 300.0);
    bar[bn * MB_INST + 4] = 12.0;
    bar[bn * MB_INST + 6] = 1.1;
    bar[bn * MB_INST + 7] = 1.2;
    bar[bn * MB_INST + 11] = 0.404;
    bar[bn * MB_INST + 14] = -1.0;
    bar[bn * MB_INST + 21] = 14.0;
    bn++;
    rect_at(bar + bn * MB_INST, 8, 250, 134, 40, 6, 1.0, 1.0, 1.0, -4, 150.0, 300.0);
    bar[bn * MB_INST + 4] = 14.0;
    bar[bn * MB_INST + 6] = 1.1;
    bar[bn * MB_INST + 7] = 1.2;
    bar[bn * MB_INST + 11] = 0.404;
    bar[bn * MB_INST + 14] = -1.0;
    bar[bn * MB_INST + 21] = 14.0;
    bn++;

    glass_forget();
    gl_adaptive_reset();
    lookahead_force_off = 1;
    gl_present(bar, bn, 0.85, 0.88, 0.92);
    bar[0 * MB_INST + 8] = 0.4;
    gl_dirty_add(0, 0, 150, 210);
    gl_dirty_add(0, 235, 150, 65);
    gl_present(bar, bn, 0.85, 0.88, 0.92);
    unsigned char *p_ref = pixels_of_fb(test_fb);

    bar[0 * MB_INST + 8] = 0.85;
    glass_forget();
    gl_adaptive_reset();
    lookahead_force_off = 0;
    gl_present(bar, bn, 0.85, 0.88, 0.92);
    bar[0 * MB_INST + 8] = 0.4;
    lookahead_batched = 0;
    gl_dirty_add(0, 0, 150, 210);
    gl_dirty_add(0, 235, 150, 65);
    gl_present(bar, bn, 0.85, 0.88, 0.92);
    unsigned char *p_opt = pixels_of_fb(test_fb);
    CHECK(lookahead_batched >= 1);
    CHECK(memcmp(p_ref, p_opt, px_bytes) == 0);
    free(p_ref);
    free(p_opt);
  }

  // 8) Same-polarity adaptive liquid glass, opt-in clear-invert, dark more_contrast (is_dark==2) easing, & .soft curve.
  SEG(adaptive_polarity) {
    float sp[3 * MB_INST];
    // 8a) Default same-polarity light adaptive (a[6] = +1.0) on black: bright densified glass (> 0.62) + dark ink (< 0.25)
    memset(sp, 0, sizeof(sp));
    rect_at(sp, 0, 0, 150, 300, 0, 0.0, 0.0, 0.0, 0, 150.0, 300.0);
    rect_at(sp + MB_INST, 15, 20, 120, 80, 6, 253.0/255.0, 252.0/255.0, 253.0/255.0, -70, 150.0, 300.0);
    sp[MB_INST + 4] = 20.0; sp[MB_INST + 6] = 1.0; sp[MB_INST + 7] = 2.0;
    sp[MB_INST + 11] = 0x67 / 255.0; sp[MB_INST + 13] = 10.0; sp[MB_INST + 14] = -1.0; sp[MB_INST + 15] = 1.0;
    rect_at(sp + 2 * MB_INST, 55, 50, 24, 20, 10, 0.14, 0.15, 0.17, 0, 150.0, 300.0);
    sp[2 * MB_INST + 4] = 6.0;
    sp[2 * MB_INST + 12] = 0.1; sp[2 * MB_INST + 13] = 0.5; sp[2 * MB_INST + 14] = 0.9; sp[2 * MB_INST + 15] = 0.5;
    sp[2 * MB_INST + 21] = 75.0; sp[2 * MB_INST + 22] = 60.0; sp[2 * MB_INST + 23] = 40.0;
    glass_forget();
    gl_adaptive_reset();
    gl_present(sp, 3, 0.0, 0.0, 0.0);
    unsigned char *px_sp = pixels_of_fb(test_fb);
    int sp_gl = px_sp[((fb_h - 1 - 60 * 2) * fb_w + 100 * 2) * 4];
    int sp_ink = px_sp[((fb_h - 1 - 60 * 2) * fb_w + 67 * 2) * 4];
    free(px_sp);
    CHECK(sp_gl > 158);
    CHECK(sp_ink < 64);

    // 8b) Opt-in clear-invert light adaptive (a[6] = -1.0) on black: dark glass (< 90) + white ink (> 190)
    sp[MB_INST + 6] = -1.0;
    glass_forget();
    gl_adaptive_reset();
    gl_present(sp, 3, 0.0, 0.0, 0.0);
    unsigned char *px_inv = pixels_of_fb(test_fb);
    int inv_gl = px_inv[((fb_h - 1 - 60 * 2) * fb_w + 100 * 2) * 4];
    int inv_ink = px_inv[((fb_h - 1 - 60 * 2) * fb_w + 67 * 2) * 4];
    free(px_inv);
    CHECK(inv_gl < 90);
    CHECK(inv_ink > 190);

    // 8c) Dark more_contrast (tint_a = 0.52 -> is_dark == 2) over white densifies (60..112) and eases smoothly dark -> white
    float mc[2 * MB_INST];
    memset(mc, 0, sizeof(mc));
    rect_at(mc, 0, 0, 150, 300, 0, 0.05, 0.05, 0.05, 0, 150.0, 300.0);
    rect_at(mc + MB_INST, 15, 20, 120, 80, 6, 32.0/255.0, 32.0/255.0, 32.0/255.0, -71, 150.0, 300.0);
    mc[MB_INST + 4] = 20.0; mc[MB_INST + 6] = 1.0; mc[MB_INST + 7] = 2.0;
    mc[MB_INST + 11] = 0.52; mc[MB_INST + 13] = 10.0; mc[MB_INST + 14] = -1.0; mc[MB_INST + 15] = 1.0;
    gl_set_fixed_dt(1.0 / 60.0);
    glass_forget();
    gl_adaptive_reset();
    gl_present(mc, 2, 0.05, 0.05, 0.05);
    rect_at(mc, 0, 0, 150, 300, 0, 1.0, 1.0, 1.0, 0, 150.0, 300.0);
    gl_present(mc, 2, 1.0, 1.0, 1.0);
    CHECK(gl_adaptive_settling() == 1);
    unsigned char *px_mc1 = pixels_of_fb(test_fb);
    int mc_f1 = px_mc1[((fb_h - 1 - 60 * 2) * fb_w + 75 * 2) * 4];
    free(px_mc1);
    for (int k = 0; k < 40; k++) gl_present(mc, 2, 1.0, 1.0, 1.0);
    unsigned char *px_mc40 = pixels_of_fb(test_fb);
    int mc_f40 = px_mc40[((fb_h - 1 - 60 * 2) * fb_w + 75 * 2) * 4];
    free(px_mc40);
    CHECK(mc_f40 < mc_f1 - 3);
    CHECK(mc_f40 >= 60 && mc_f40 <= 112);
    CHECK(gl_adaptive_settling() == 0);

    // 8d) .soft progressive scroll-edge (kind == 5, a[22] = -1.0, col.a = 0.96): dark on dark matches ground; dark on white dissolves top & fades bottom
    float ap[2 * MB_INST];
    memset(ap, 0, sizeof(ap));
    rect_at(ap, 0, 0, 150, 300, 0, 0.08, 0.08, 0.08, 0, 150.0, 300.0);
    rect_at(ap + MB_INST, 0, 0, 150, 68.0, 5, 0.08, 0.08, 0.08, -72, 150.0, 300.0);
    ap[MB_INST + 6] = 1.0; ap[MB_INST + 7] = 12.0; ap[MB_INST + 11] = 0.96; ap[MB_INST + 15] = 1.0;
    ap[MB_INST + 22] = -1.0; ap[MB_INST + 54] = 68.0; ap[MB_INST + 55] = 20.0;
    glass_forget();
    gl_adaptive_reset();
    gl_present(ap, 2, 0.08, 0.08, 0.08);
    unsigned char *px_same = pixels_of_fb(test_fb);
    int same_r = px_same[((fb_h - 1 - 16 * 2) * fb_w + 75 * 2) * 4];
    free(px_same);
    rect_at(ap, 0, 0, 150, 300, 0, 1.0, 1.0, 1.0, 0, 150.0, 300.0);
    glass_forget();
    gl_adaptive_reset();
    gl_present(ap, 2, 1.0, 1.0, 1.0);
    unsigned char *px_opp = pixels_of_fb(test_fb);
    int opp_top_r = px_opp[((fb_h - 1 - 10 * 2) * fb_w + 75 * 2) * 4];
    int opp_bot_r = px_opp[((fb_h - 1 - 65 * 2) * fb_w + 75 * 2) * 4];
    free(px_opp);
    CHECK(abs(same_r - 20) <= 3);
    CHECK(opp_top_r <= 45);
    CHECK(opp_bot_r >= 225);
  }

  CHECK(feedback_loops == 0);
  CHECK(glGetError() == GL_NO_ERROR);

  gl_set_fixed_dt(0.0);
  if (canvas_fb) {
    glDeleteFramebuffers(1, &canvas_fb);
    glDeleteTextures(1, &canvas_tex);
    canvas_lost();
  }
  // Two windows' adaptive glass in one context (a host of several windows: linux_render.c's RenderWin): a read back of
  // one window's frame, polled in another's, never said of the slot of the same number there, but told the keeper of
  // the window it was made in; one of a window let go since (another instance of its number) not said of this one;
  // each window's settled slots and bare words' state its own as they are swapped (gl_win_glass_take / put); ad_forget
  // lets go of the window in place's read backs alone.
  SEG(ad_rb_windows) {
    gl_adaptive_reset();
    ad_rb_poll_late = 0;
    ensure_ad_tex();
    CHECK(ad_rb[0].pbo != 0 && ad_rb[1].pbo != 0 && ad_rb[2].pbo != 0);
    gl_ad_conv_beside = test_ad_conv_beside;
    beside_told = 0;
    // read back in window 1's frame, polled in window 2's: told window 1's keeper, not slot 3 of window 2
    gl_win_id = 2, gl_win_gen = 22;
    test_ad_rb_put(0, 1, 11, 40);
    ad_poll_readbacks();
    CHECK(ad_conv_serial[3] == 0 && ad_conv_serial[5] == 0);
    CHECK(beside_told == 1 && beside_wid == 1 && beside_gen == 11 && beside_slot == 3 && beside_serial == 40);
    CHECK(ad_rb[0].fence == NULL && ad_rb[0].mask == 0);
    // read back in window 2's own frame: its slot 3 settled as of it, nothing told beside
    beside_told = 0;
    test_ad_rb_put(1, 2, 22, 41);
    ad_poll_readbacks();
    CHECK(ad_conv_serial[3] == 41 && ad_conv_serial[5] == 0 && beside_told == 0);
    // an earlier instance of window 2 (closed, its number given again): not this one's slots
    ad_conv_serial[3] = 0;
    test_ad_rb_put(2, 2, 21, 42);
    ad_poll_readbacks();
    CHECK(ad_conv_serial[3] == 0 && beside_told == 1 && beside_gen == 21);
    // none to keep another window's: dropped, the fence let go all the same
    gl_ad_conv_beside = NULL;
    beside_told = 0;
    test_ad_rb_put(0, 1, 11, 43);
    ad_poll_readbacks();
    CHECK(ad_conv_serial[3] == 0 && beside_told == 0 && ad_rb[0].fence == NULL);
    // ad_forget: the window in place's read back let go of, another window's still waited for
    test_ad_rb_put(0, 1, 11, 44);
    test_ad_rb_put(1, 2, 22, 45);
    ad_forget();
    CHECK(ad_rb[0].mask != 0 && ad_rb[1].mask == 0);
    gl_ad_conv_beside = test_ad_conv_beside;
    beside_told = 0;
    ad_poll_readbacks();
    CHECK(beside_told == 1 && beside_serial == 44 && ad_conv_serial[3] == 0);
    // each window's settled slots and bare words' state its own as one window or another is in place
    gl_win_glass a, b;
    memset(&b, 0, sizeof b);
    ad_conv_serial[2] = 9;
    veil_slots[0].who = 7.0f;
    veil_cur = 1;
    veil_tex[0] = 901, veil_tex[1] = 902, veil_fb[0] = 903, veil_fb[1] = 904;
    __atomic_store_n(&veil_settling, 1, __ATOMIC_RELEASE);
    gl_win_glass_take(&a);
    gl_win_glass_put(&b);
    CHECK(ad_conv_serial[2] == 0 && veil_slots[0].who == 0.0f && veil_cur == 0 && veil_tex[0] == 0 && veil_fb[1] == 0);
    CHECK(veil_settling_now() == 0);
    gl_win_glass_put(&a);
    CHECK(ad_conv_serial[2] == 9 && veil_slots[0].who == 7.0f && veil_cur == 1 && veil_tex[1] == 902 &&
          veil_fb[0] == 903 && veil_settling_now() == 1);
    // (the made-up names never reach GL)
    veil_tex[0] = veil_tex[1] = veil_fb[0] = veil_fb[1] = 0;
    veil_cur = 0;
    gl_win_id = 0, gl_win_gen = 0;
    gl_ad_conv_beside = NULL;
    gl_adaptive_reset();
    for (int i = 0; i < MB_AD_RB_N; i++) {
      if (ad_rb[i].fence) glDeleteSync(ad_rb[i].fence);
      ad_rb[i].fence = NULL;
      ad_rb[i].mask = 0;
      ad_rb[i].wid = 0;
      ad_rb[i].gen = 0;
    }
  }
  // Atlas pages: a page added keeps page 0's texels, a glyph whose v is a page down is drawn from page 1, and a page
  // given back leaves page 0 as it was.
  SEG(atlas_pages) {
    GLuint original_atlas = atlas, original_catlas = catlas;
    int logical[2], physical[2], held[2];
    uint64_t written[2][MB_ATLAS_PAGES_MOST];
    memcpy(written, gl_atlas_written_plots, sizeof written);
    for (int c = 0; c < 2; c++) {
      logical[c] = gl_atlas_side[c];
      physical[c] = gl_atlas_tex_side[c];
      held[c] = gl_atlas_have[c];
    }
    atlas = gl_atlas_first(0, gl_atlas_initial_side(0), gl_max_2d, gl_max_3d, logical[0], 1);
    catlas = 0;
    gl_atlas_tex_side[1] = 0;
    gl_atlas_have[0] = gl_atlas_have[1] = 1;
    // Render each added glyph at 1:1. All earlier pixels must survive each replacement, including a refused one.
    const int xs[] = {64, 1100, 2200, 64};
    const uint8_t values[] = {200, 90, 145, 255};
    float glyphs[4 * MB_INST];
    uint8_t previous[4][16 * 16 * 4];
    CHECK(!catlas && gl_atlas_tex_side[0] == 1024);
    for (int k = 0; k < 4; k++) {
      uint8_t data[16 * 16 * 4];
      memset(data, values[k], sizeof data);
      if (k == 3) {
        CHECK(!catlas);
        for (int i = 0; i < 16 * 16; i++) data[i * 4 + 1] = data[i * 4 + 2] = 0;
      }
      if (k == 2) {
        GLuint old = atlas;
        sim_reject_3d_over = 2048;
        CHECK(!gl_atlas_prepare_upload(0, xs[k], 64, 16, 16));
        CHECK(atlas == old && gl_atlas_tex_side[0] == 2048 && gl_atlas_side_for(0) == 2048);
        CHECK(glGetError() == GL_NO_ERROR);
        sim_reject_3d_over = 0;
        gl_atlas_side[0] = MB_ATLAS;
      }
      atlas_copy_calls = 0;
      atlas_copy_texels = 0;
      CHECK(gl_atlas_sub(k == 3, xs[k], 64, 16, 16, data));
      if (k < 3) {
        CHECK(gl_atlas_tex_side[0] == (1024 << k) && gl_atlas_side_for(0) == MB_ATLAS);
        CHECK(atlas_copy_calls == k && atlas_copy_texels == (size_t)k * 512 * 512);
      } else {
        CHECK(catlas && gl_atlas_tex_side[1] == MB_ATLAS_COLOR);
      }
      float *g = glyphs + k * MB_INST;
      rect_at(g, 10 + 20 * k, 10, 8, 8, k == 3 ? 3 : 1, 1, 1, 1, 0, 150, 300);
      g[12] = xs[k] + (k == 3 ? 16384 : 0);
      g[13] = 64;
      g[14] = g[15] = 16;
      glass_forget();
      reset_counters(test_fb);
      gl_present(glyphs, k + 1, 0, 0, 0);
      unsigned char *pixels = pixels_of_fb(test_fb);
      for (int i = 0; i <= k; i++) {
        for (int y = 0; y < 16; y++) {
          unsigned char *row = pixels + ((fb_h - 21 - y) * fb_w + 20 + i * 40) * 4;
          if (i < k) CHECK(!memcmp(previous[i] + y * 64, row, 64));
          else memcpy(previous[i] + y * 64, row, 64);
        }
        unsigned char *mid = previous[i] + (8 * 16 + 8) * 4;
        CHECK(abs((int)mid[0] - values[i]) <= 2);
        if (i == 3) CHECK(mid[1] <= 2 && mid[2] <= 2);
      }
      free(pixels);
      CHECK(glGetError() == GL_NO_ERROR);
    }
    // First use can be a second page. Allocate both layers in one call and sample the second.
    glDeleteTextures(1, &catlas);
    catlas = 0;
    gl_atlas_tex_side[1] = 0;
    int calls = sim_tex_storage_3d_calls;
    CHECK(gl_atlas_pages(1, 2) && catlas && gl_atlas_have[1] == 2);
    CHECK(sim_tex_storage_3d_calls == calls + 1 && !gl_atlas_written_plots[1][0]);
    uint8_t green[16 * 16 * 4] = {0};
    for (int i = 0; i < 16 * 16; i++) green[i * 4 + 1] = green[i * 4 + 3] = 255;
    CHECK(gl_atlas_sub(1, 64, MB_ATLAS_COLOR + 64, 16, 16, green));
    float *colour = glyphs + 3 * MB_INST;
    colour[13] = MB_ATLAS_COLOR + 64;
    glass_forget();
    reset_counters(test_fb);
    gl_present(colour, 1, 0, 0, 0);
    unsigned char *rgba = pixels_of_fb(test_fb);
    unsigned char *centre = rgba + ((fb_h - 29) * fb_w + 148) * 4;
    CHECK(centre[0] <= 2 && centre[1] >= 253 && centre[2] <= 2);
    free(rgba);
    CHECK(glGetError() == GL_NO_ERROR);
    glDeleteTextures(1, &catlas);
    catlas = 0;
    gl_atlas_tex_side[1] = 0;
    gl_atlas_have[1] = 1;
    int seen = gl_oom_seen, pending = gl_oom_trim_pending;
    gl_oom_seen = gl_oom_trim_pending = 0;
    sim_storage_3d_error = GL_OUT_OF_MEMORY;
    sim_reject_3d_over = 512;
    CHECK(!gl_atlas_pages(1, 2) && catlas && gl_atlas_have[1] == 2);
    CHECK(gl_atlas_side_for(1) == 512 && gl_atlas_tex_side[1] == 512);
    CHECK(gl_oom_seen && gl_oom_trim_pending && glGetError() == GL_NO_ERROR);
    sim_reject_3d_over = 0;
    sim_storage_3d_error = GL_INVALID_VALUE;
    gl_oom_seen = seen;
    gl_oom_trim_pending = pending;
    glDeleteTextures(1, &atlas);
    glDeleteTextures(1, &catlas);
    atlas = original_atlas;
    catlas = original_catlas;
    memcpy(gl_atlas_written_plots, written, sizeof written);
    for (int c = 0; c < 2; c++) {
      gl_atlas_side[c] = logical[c];
      gl_atlas_tex_side[c] = physical[c];
      gl_atlas_have[c] = held[c];
    }
    printf("gles_render: atlas growth, sparse copies and colour upload ok\n");
    const int side = MB_ATLAS;
    uint8_t c0[16 * 16], c1[16 * 16];
    memset(c0, 200, sizeof c0);
    memset(c1, 90, sizeof c1);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glBindTexture(GL_TEXTURE_2D_ARRAY, atlas);
    gl_atlas_sub(0, 0, 0, 16, 16, c0);
    CHECK(gl_atlas_have[0] == 1);
    atlas_copy_texels = 0;
    CHECK(gl_atlas_pages(0, 2) == 1 && gl_atlas_have[0] == 2);
    CHECK(atlas_copy_texels == 512 * 512);
    glBindTexture(GL_TEXTURE_2D_ARRAY, atlas);
    gl_atlas_sub(0, 0, side, 16, 16, c1);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    float scene[2 * MB_INST];
    rect_at(scene, 10, 10, 40, 40, 1, 1.0, 1.0, 1.0, 0, 150.0, 300.0);
    scene[12] = 0.0;
    scene[13] = 0.0;
    scene[14] = 16.0;
    scene[15] = 16.0;
    rect_at(scene + MB_INST, 60, 10, 40, 40, 1, 1.0, 1.0, 1.0, 0, 150.0, 300.0);
    scene[MB_INST + 12] = 0.0;
    scene[MB_INST + 13] = (double)side;
    scene[MB_INST + 14] = 16.0;
    scene[MB_INST + 15] = 16.0;
    glass_forget();
    reset_counters(test_fb);
    gl_present(scene, 2, 0.0, 0.0, 0.0);
    unsigned char *px = pixels_of_fb(test_fb);
    // (rows from the bottom: the quads' middles, 30 points down, 30 and 80 across, at 2 pixels a point)
    size_t row = (size_t)(fb_h - 1 - 60) * (size_t)fb_w * 4;
    int r0 = px[row + 60 * 4], r1 = px[row + 160 * 4];
    CHECK(abs(r0 - 200) <= 2);
    CHECK(abs(r1 - 90) <= 2);
    free(px);
    CHECK(gl_atlas_pages(0, 1) == 1 && gl_atlas_have[0] == 1);
    CHECK(!gl_atlas_written_plots[0][1]);
    glass_forget();
    reset_counters(test_fb);
    gl_present(scene, 1, 0.0, 0.0, 0.0);
    px = pixels_of_fb(test_fb);
    CHECK(abs((int)px[row + 60 * 4] - 200) <= 2);
    free(px);
    if (failed) fprintf(stderr, "gles_render_test: atlas pages r0=%d r1=%d\n", r0, r1);
  }

  // V9-Tab-Wide-Dispersion: Role 4 over vertical dark strokes reaching under its top lip (@3x, 160x100pt -> 480x300px).
  // At chroma 0.04 the lip parts colours by a hair; at 0.16 (tab_lens_dispersion) it enters the lifted-lens dispersion
  // branch: many times more coloured pixels along the top lip, zero in the lens interior, zero outside the lens, and a
  // single stroke's yellow copies appear only to its left while cyan copies appear only to its right.
  SEG(tab_wide_dispersion) {
    int saved_w = fb_w, saved_h = fb_h;
    double saved_cur_w = cur_w, saved_cur_h = cur_h, saved_scale = cur_scale;
    GLuint saved_target = target_fb;
    const int VW = 160, VH = 100;
    fb_w = VW * 3;
    fb_h = VH * 3;
    cur_w = VW;
    cur_h = VH;
    cur_scale = 3.0;
    GLuint vtex = 0, vfb = 0;
    glGenTextures(1, &vtex);
    glBindTexture(GL_TEXTURE_2D, vtex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
    glGenFramebuffers(1, &vfb);
    glBindFramebuffer(GL_FRAMEBUFFER, vfb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, vtex, 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    target_fb = vfb;

    float tw[20 * MB_INST];
    unsigned char *pxw[3] = {NULL, NULL, NULL};
    for (int pass = 0; pass < 3; pass++) {
      int n = 0;
      rect_at(tw, 0.0, 0.0, VW, VH, 0, 246.0 / 255.0, 244.0 / 255.0, 240.0 / 255.0, 0.0, VW, VH);
      n++;
      for (int k = 0; k < (pass < 2 ? 12 : 1); k++) {
        rect_at(tw + n * MB_INST, pass < 2 ? 45.0 + k * 6.0 : 80.0, 1.5, 1.0, 10.5, 0,
                26.0 / 255.0, 26.0 / 255.0, 26.0 / 255.0, 0.0, VW, VH);
        n++;
      }
      float *l = tw + n * MB_INST;
      rect_at(l, 35.0, 9.0, 90.0, 62.0, 6, 1.0, 1.0, 1.0, -572.0 - pass, VW, VH);
      n++;
      l[4] = 31.0; l[6] = 1.0; l[7] = -64.0;
      l[11] = 0.0; l[12] = 1.0; l[13] = 13.5;
      l[15] = 1.0; l[21] = 13.5; l[22] = pass == 0 ? 0.04 : 0.16; l[23] = 0.0;
      glass_forget();
      reset_counters(vfb);
      gl_present(tw, n, 246.0 / 255.0, 244.0 / 255.0, 240.0 / 255.0);
      pxw[pass] = pixels_of_fb(vfb);
    }
    int lip[2] = {0, 0}, mid[2] = {0, 0}, out_diff = 0, mid_diff = 0;
    for (int pass = 0; pass < 2; pass++) {
      for (int py = 27; py < 45; py++)
        for (int px_x = 126; px_x < 354; px_x++) {
          unsigned char *c = pxw[pass] + ((size_t)(fb_h - 1 - py) * (size_t)fb_w + (size_t)px_x) * 4;
          int mx = c[0] > c[1] ? (c[0] > c[2] ? c[0] : c[2]) : (c[1] > c[2] ? c[1] : c[2]);
          int mn = c[0] < c[1] ? (c[0] < c[2] ? c[0] : c[2]) : (c[1] < c[2] ? c[1] : c[2]);
          if (mx - mn >= 48) lip[pass]++;
        }
      for (int py = 84; py < 156; py++)
        for (int px_x = 180; px_x < 300; px_x++) {
          unsigned char *c = pxw[pass] + ((size_t)(fb_h - 1 - py) * (size_t)fb_w + (size_t)px_x) * 4;
          int mx = c[0] > c[1] ? (c[0] > c[2] ? c[0] : c[2]) : (c[1] > c[2] ? c[1] : c[2]);
          int mn = c[0] < c[1] ? (c[0] < c[2] ? c[0] : c[2]) : (c[1] < c[2] ? c[1] : c[2]);
          if (mx - mn >= 48) mid[pass]++;
        }
    }
    for (int py = 84; py < 156; py++)
      for (int px_x = 180; px_x < 300; px_x++)
        for (int ch = 0; ch < 3; ch++) {
          size_t idx = ((size_t)(fb_h - 1 - py) * (size_t)fb_w + (size_t)px_x) * 4 + (size_t)ch;
          int d = abs((int)pxw[0][idx] - (int)pxw[1][idx]);
          if (d > mid_diff) mid_diff = d;
        }
    for (int py = 0; py < 21; py++)
      for (int px_x = 0; px_x < fb_w; px_x++)
        for (int ch = 0; ch < 3; ch++) {
          size_t idx = ((size_t)(fb_h - 1 - py) * (size_t)fb_w + (size_t)px_x) * 4 + (size_t)ch;
          int d = abs((int)pxw[0][idx] - (int)pxw[1][idx]);
          if (d > out_diff) out_diff = d;
        }
    printf("gles_render: v9_tab_wide_dispersion lip_coloured=(%d,%d) mid_coloured=(%d,%d) mid_diff=%d out_diff=%d\n",
           lip[0], lip[1], mid[0], mid[1], mid_diff, out_diff);
    CHECK(lip[1] >= 150 && lip[1] >= 3 * lip[0] && mid[0] == 0 && mid[1] == 0 && mid_diff <= 2 && out_diff == 0);
    int side[4] = {0, 0, 0, 0};
    for (int py = 33; py < 42; py++)
      for (int px_x = 222; px_x < 261; px_x++) {
        unsigned char *c = pxw[2] + ((size_t)(fb_h - 1 - py) * (size_t)fb_w + (size_t)px_x) * 4;
        int yellow = c[2] + 30 <= (c[0] < c[1] ? c[0] : c[1]);
        int cyan = c[0] + 30 <= (c[1] < c[2] ? c[1] : c[2]);
        side[px_x < 241 ? 0 : 2] += yellow;
        side[px_x < 241 ? 1 : 3] += cyan;
      }
    printf("gles_render: v9_tab_wide_dispersion sides yellow_left=%d cyan_left=%d yellow_right=%d cyan_right=%d\n",
           side[0], side[1], side[2], side[3]);
    CHECK(side[0] >= 20 && side[1] == 0 && side[2] == 0 && side[3] >= 20);
    free(pxw[0]);
    free(pxw[1]);
    free(pxw[2]);
    glass_forget();
    glDeleteFramebuffers(1, &vfb);
    glDeleteTextures(1, &vtex);
    fb_w = saved_w;
    fb_h = saved_h;
    cur_w = saved_cur_w;
    cur_h = saved_cur_h;
    cur_scale = saved_scale;
    target_fb = saved_target;
  }

  // Content lens (kind == 8) 2-level downsample pyramid + 256px aligned pool + tight defocus bounds:
  // verifies large-blur pyramid output stays centered, blurred, feedback-free, and avoids per-frame FBO churn.
  SEG(content_lens) {
    int saved_w = fb_w, saved_h = fb_h;
    double saved_cur_w = cur_w, saved_cur_h = cur_h, saved_scale = cur_scale;
    GLuint saved_target = target_fb;
    const int LW = 100, LH = 80, LS = 2;
    fb_w = LW * LS;
    fb_h = LH * LS;
    cur_w = LW;
    cur_h = LH;
    cur_scale = (double)LS;
    GLuint ltex = 0, lfb = 0;
    glGenTextures(1, &ltex);
    glBindTexture(GL_TEXTURE_2D, ltex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
    glGenFramebuffers(1, &lfb);
    glBindFramebuffer(GL_FRAMEBUFFER, lfb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ltex, 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    target_fb = lfb;

    glass_free();
    lens_levels_rebuilt = 0;
    float frames[8 * MB_INST];
    // Sweep blur from 2.0 -> 7.1 pt (at 2x scale: sp = 4..14.2 px -> lk = 1..2): aligned pool allocates once.
    for (int step = 0; step < 6; step++) {
      double blur = 2.0 + step * 1.02;
      int n = 0;
      rect_at(frames + n * MB_INST, 0, 0, LW, LH, 0, 0.95, 0.95, 0.95, 0, LW, LH); n++;
      rect_at(frames + n * MB_INST, 4, 16, 92, 48, 8, 1.0, 1.0, 1.0, 0, LW, LH);
      frames[n * MB_INST + 4] = 16.0;
      frames[n * MB_INST + 7] = blur;
      frames[n * MB_INST + 11] = 1.0;
      frames[n * MB_INST + 12] = 1.0;
      frames[n * MB_INST + 13] = 0.0;
      frames[n * MB_INST + 14] = 0.0;
      frames[n * MB_INST + 15] = 1.0;
      n++;
      // Small dark square icon centered at x=30, y=38 (remaining right side is empty air)
      rect_at(frames + n * MB_INST, 20, 28, 20, 20, 0, 0.05, 0.05, 0.05, 0, LW, LH); n++;
      gl_present(frames, n, 0.95, 0.95, 0.95);
    }
    CHECK(lens_levels_rebuilt == 1);
    CHECK(feedback_loops == 0);
    CHECK(glGetError() == GL_NO_ERROR);
    unsigned char *pix = pixels_of_fb(target_fb);
    // Center of icon (30, 38) darkened; left/right halos mirrored across x = 30.0 pt (pixel centers 28.5 and 91.5,
    // both 11.5 px outside [40, 80)) must be symmetric (catches any sub-pixel pyramid UV shift at lk = 2);
    // far right empty area (84, 38) stays clean background.
    int cx = 30 * LS, cy = (LH - 38) * LS;
    int hlx = 14 * LS, hrx = 46 * LS - 1, rx = 84 * LS;
    int c_r = pix[(cy * fb_w + cx) * 4];
    int hl_r = pix[(cy * fb_w + hlx) * 4];
    int hr_r = pix[(cy * fb_w + hrx) * 4];
    int r_r = pix[(cy * fb_w + rx) * 4];
    CHECK(c_r < 200);
    CHECK(hr_r < r_r - 3 && hr_r > c_r);
    CHECK(hl_r < r_r - 3 && hl_r > c_r);
    CHECK(abs(hl_r - hr_r) <= 2);
    CHECK(r_r >= 240);
    free(pix);
    // Odd-dimension child at lk = 2 (odd pw/ph after 1/2 & 1/4 ceiling halving) must also stay symmetric and clean.
    {
      int n = 0;
      rect_at(frames + n * MB_INST, 0, 0, LW, LH, 0, 0.95, 0.95, 0.95, 0, LW, LH); n++;
      rect_at(frames + n * MB_INST, 4, 15, 91, 49, 8, 1.0, 1.0, 1.0, 0, LW, LH);
      frames[n * MB_INST + 4] = 16.0;
      frames[n * MB_INST + 7] = 6.5;
      frames[n * MB_INST + 11] = 1.0;
      frames[n * MB_INST + 12] = 1.0;
      frames[n * MB_INST + 13] = 0.0;
      frames[n * MB_INST + 14] = 0.0;
      frames[n * MB_INST + 15] = 1.0;
      n++;
      rect_at(frames + n * MB_INST, 20.5, 27.5, 19.0, 19.0, 0, 0.05, 0.05, 0.05, 0, LW, LH); n++;
      gl_present(frames, n, 0.95, 0.95, 0.95);
      CHECK(lens_levels_rebuilt == 1);
      CHECK(feedback_loops == 0);
      CHECK(glGetError() == GL_NO_ERROR);
      unsigned char *opix = pixels_of_fb(target_fb);
      int ocy = (LH - 37) * LS;
      int ohl = opix[(ocy * fb_w + 15 * LS) * 4];
      int ohr = opix[(ocy * fb_w + (45 * LS - 1)) * 4];
      CHECK(ohl < 238 && ohr < 238 && abs(ohl - ohr) <= 2);
      free(opix);
    }
    printf("gles_render: content_lens pyramid + aligned pool ok (center=%d haloL=%d haloR=%d bg=%d rebuilds=%d)\n",
           c_r, hl_r, hr_r, r_r, lens_levels_rebuilt);
    glass_free();
    glDeleteFramebuffers(1, &lfb);
    glDeleteTextures(1, &ltex);
    fb_w = saved_w;
    fb_h = saved_h;
    cur_w = saved_cur_w;
    cur_h = saved_cur_h;
    cur_scale = saved_scale;
    target_fb = saved_target;
  }

  // 13) Post-sleep lifecycle (mb_render_trim resetting canvas_fb/canvas_tex/canvas_ok) + incomplete read-framebuffer
  //     guard in blur_into (surface teardown race never caches a poisoned/black slot):
  SEG(android_sleep_trim) {
    glass_free();
    const int W = 150, H = 300, S = 2;
    const double bg[3] = {245.0 / 255.0, 241.0 / 255.0, 237.0 / 255.0};
    float sc[5 * MB_INST];
    rect_at(sc + 0 * MB_INST, 0, 0, W, H, 0, bg[0], bg[1], bg[2], 0, W, H);
    rect_at(sc + 1 * MB_INST, 8, 12, W - 16, 14, 0, 0.25, 0.27, 0.30, 0, W, H);
    // Top progressive blur scrim (kind == 5)
    rect_at(sc + 2 * MB_INST, 0, 0, W, 32, 5, bg[0], bg[1], bg[2], -501, W, H);
    sc[2 * MB_INST + 6] = 1.0;
    sc[2 * MB_INST + 7] = 6.0;
    sc[2 * MB_INST + 11] = 0.93;
    sc[2 * MB_INST + 15] = 1.0;
    sc[2 * MB_INST + 54] = 32.0;
    sc[2 * MB_INST + 55] = 32.0;
    // Bottom Regular Liquid Glass pill (kind == 6, 0xFDFCFD67)
    rect_at(sc + 3 * MB_INST, 16, 44, 68, 26, 6, 253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0, -502, W, H);
    sc[3 * MB_INST + 4] = 12.0;
    sc[3 * MB_INST + 6] = 1.35;
    sc[3 * MB_INST + 7] = 5.0;
    sc[3 * MB_INST + 11] = (double)0x67 / 255.0;
    sc[3 * MB_INST + 13] = 14.0;
    sc[3 * MB_INST + 15] = 1.0;
    sc[3 * MB_INST + 21] = 8.0;
    // Small foreground icon drawn on top of the glass pill
    rect_at(sc + 4 * MB_INST, 46, 53, 8, 8, 0, 0.12, 0.12, 0.14, 0, W, H);

    // 1) Warm up canvas_fb (canvas_ok == 1) and an offscreen MB_LAYER_TEX layer, then run mb_render_trim() followed by
    //    a stationary partial frame that only marks the tiny 8x8 foreground icon dirty (under_now unchanged, no scroll).
    float layer_sc[MB_INST];
    rect_at(layer_sc, 0, 0, 16, 16, 0, 0.2, 0.6, 0.9, 0, 16, 16);
    CHECK(gl_layer_render(7, 32, 32, 2.0, layer_sc, 1) == 1);
    GLuint layer_tex_before = mb_layer_gl_tex(7);
    CHECK(layer_tex_before != 0 && glIsTexture(layer_tex_before));

    gl_present(sc, 5, bg[0], bg[1], bg[2]);
    sc[4 * MB_INST + 8] = 0.16;
    gl_dirty_add(46, 53, 8, 8);
    gl_present(sc, 5, bg[0], bg[1], bg[2]);
    CHECK(canvas_fb != 0 && canvas_ok == 1);
    CHECK(surface_as_fresh(test_fb));

    mb_render_trim();
    CHECK(canvas_fb == 0 && canvas_tex == 0 && canvas_ok == 0);
    CHECK(mb_layer_gl_tex(7) == layer_tex_before && glIsTexture(layer_tex_before));
    for (int i = 0; i < MB_GLASS_SLOTS; i++) CHECK(slots[i].bt == 0 && slots[i].valid == 0);

    sc[4 * MB_INST + 8] = 0.20;
    gl_dirty_add(46, 53, 8, 8);
    int made_before = blurs_made;
    gl_present(sc, 5, bg[0], bg[1], bg[2]);
    CHECK(blurs_made >= made_before + 2);
    CHECK(canvas_fb != 0 && canvas_ok == 1);
    CHECK(surface_as_fresh(test_fb));
    unsigned char *px = pixels_of_fb(test_fb);
    // Pill interior away from the 8x8 icon (x=28pt, y=57pt -> GL row (H - 57) * S) must stay bright, never dark/double-composited
    int pill_idx = (((H - 57) * S) * fb_w + 28 * S) * 4;
    CHECK(px[pill_idx] >= 220 && px[pill_idx + 1] >= 218 && px[pill_idx + 2] >= 215);
    free(px);

    // 2) Incomplete read framebuffer during surface teardown: blur_into must refuse to mark slots[].valid = 1 and set
    //    pictures_missing = 1 so the first stationary frame on the restored surface redraws whole with clean blurs.
    GLuint bad_fb = 0;
    glGenFramebuffers(1, &bad_fb);
    glass_forget();
    target_fb = bad_fb;
    gl_present(sc, 5, bg[0], bg[1], bg[2]);
    for (int i = 0; i < MB_GLASS_SLOTS; i++) CHECK(slots[i].valid == 0);
    CHECK(pictures_missing == 1);
    for (int i = 0; i < 16 && glGetError() != GL_NO_ERROR; i++) {}

    target_fb = test_fb;
    glDeleteFramebuffers(1, &bad_fb);
    // Stationary partial frame (only a 4x4 corner far from glass marked dirty, zero scroll): must self-heal whole!
    gl_dirty_add(130, 260, 4, 4);
    made_before = blurs_made;
    gl_present(sc, 5, bg[0], bg[1], bg[2]);
    CHECK(blurs_made >= made_before + 2);
    CHECK(pictures_missing == 0);
    int valid_cnt = 0;
    for (int i = 0; i < MB_GLASS_SLOTS; i++) if (slots[i].valid) valid_cnt++;
    CHECK(valid_cnt >= 2);
    CHECK(surface_as_fresh(test_fb));
    CHECK(feedback_loops == 0);
    CHECK(glGetError() == GL_NO_ERROR);
    gl_layer_destroy(7);
    printf("gles_render: android_sleep_trim_and_teardown_blit_guard ok\n");
  }

  // Constrained GLES3 glyph-atlas side fallback (Android 16 emulator gfxstream rejecting 4096 GL_TEXTURE_2D_ARRAY
  // when GL_MAX_3D_TEXTURE_SIZE < 4096, plus GL_MAX_TEXTURE_SIZE < 4096 GPUs, without shrinking healthy 4096 GPUs).
  SEG(atlas_size_fallback) {
    CHECK(mb_atlas_floor_pow2(4096) == 4096);
    CHECK(mb_atlas_floor_pow2(3072) == 2048);
    CHECK(mb_atlas_floor_pow2(2048) == 2048);
    CHECK(mb_atlas_floor_pow2(0) == 0);
    CHECK(mb_atlas_side_initial(4096, 8192) == 4096);
    CHECK(mb_atlas_side_initial(4096, 3072) == 2048);
    CHECK(mb_atlas_side_initial(4096, 2048) == 2048);
    CHECK(mb_atlas_side_fallback(4096, 2048) == 2048);
    CHECK(mb_atlas_side_fallback(4096, 1500) == 1024);
    CHECK(mb_atlas_side_fallback(4096, 8192) == 2048);
    CHECK(mb_atlas_side_fallback(256, 256) == 0);

    GLuint saved_atlas = atlas, saved_catlas = catlas;
    int saved_side0 = gl_atlas_side[0], saved_side1 = gl_atlas_side[1];
    int saved_tex_side[2];
    uint64_t saved_plots[2][MB_ATLAS_PAGES_MOST];
    memcpy(saved_tex_side, gl_atlas_tex_side, sizeof saved_tex_side);
    memcpy(saved_plots, gl_atlas_written_plots, sizeof saved_plots);
    int saved_have0 = gl_atlas_have[0], saved_have1 = gl_atlas_have[1];
    int saved_fail0 = gl_atlas_fail_most[0], saved_fail1 = gl_atlas_fail_most[1];

    // 1) Healthy GPU (max_2d=8192, max_3d=2048, driver allows 4096 GL_TEXTURE_2D_ARRAY): keeps full 4096.
    sim_max_2d = 8192;
    sim_max_3d = 2048;
    sim_reject_3d_over = 0;
    sim_tex_storage_3d_calls = 0;
    sim_tex_storage_3d_fails = 0;
    GLuint t_ok = gl_atlas_make_init(0, sim_max_2d, sim_max_3d);
    CHECK(t_ok != 0 && gl_atlas_side_for(0) == 4096 && sim_tex_storage_3d_fails == 0);
    glDeleteTextures(1, &t_ok);

    // 2) Low GL_MAX_TEXTURE_SIZE=2048 GPU: starts directly at 2048 with 0 failed storage attempts.
    sim_max_2d = 2048;
    sim_max_3d = 2048;
    sim_reject_3d_over = 2048;
    sim_tex_storage_3d_calls = 0;
    sim_tex_storage_3d_fails = 0;
    GLuint t_low = gl_atlas_make_init(0, sim_max_2d, sim_max_3d);
    CHECK(t_low != 0 && gl_atlas_side_for(0) == 2048 && sim_tex_storage_3d_calls == 1 && sim_tex_storage_3d_fails == 0);
    glDeleteTextures(1, &t_low);

    // 3) Android 16 gfxstream simulation: GL_MAX_TEXTURE_SIZE=8192, GL_MAX_3D_TEXTURE_SIZE=2048, and
    //    glTexStorage3D(GL_TEXTURE_2D_ARRAY, 4096, 4096, 1) fails with GL_INVALID_VALUE.
    //    Verify automatic fallback to 2048 + multi-page upload + real rendered pixels from both page 0 and page 1!
    sim_max_2d = 8192;
    sim_max_3d = 2048;
    sim_reject_3d_over = 2048;
    sim_tex_storage_3d_calls = 0;
    sim_tex_storage_3d_fails = 0;
    atlas = gl_atlas_make_init(0, sim_max_2d, sim_max_3d);
    catlas = gl_atlas_make_init(1, sim_max_2d, sim_max_3d);
    gl_atlas_have[0] = atlas ? 1 : 0;
    gl_atlas_have[1] = catlas ? 1 : 0;
    gl_atlas_fail_most[0] = gl_atlas_fail_most[1] = 0;
    CHECK(atlas != 0 && catlas != 0);
    CHECK(gl_atlas_side_for(0) == 2048 && gl_atlas_side_for(1) == 1024);
    CHECK(sim_tex_storage_3d_fails == 1);
    CHECK(gl_atlas_most(0) == mb_atlas_pages_cap(2048, 1, gl_atlas_layers_most));

    uint8_t g0[16 * 16], g1[16 * 16];
    memset(g0, 200, sizeof g0);
    memset(g1, 90, sizeof g1);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glBindTexture(GL_TEXTURE_2D_ARRAY, atlas);
    gl_atlas_sub(0, 0, 0, 16, 16, g0);
    CHECK(gl_atlas_pages(0, 2) == 1 && gl_atlas_have[0] == 2);
    glBindTexture(GL_TEXTURE_2D_ARRAY, atlas);
    gl_atlas_sub(0, 0, 2048, 16, 16, g1);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);

    float sc[2 * MB_INST];
    rect_at(sc, 10, 10, 40, 40, 1, 1.0, 1.0, 1.0, 0, 150.0, 300.0);
    sc[12] = 0.0;
    sc[13] = 0.0;
    sc[14] = 16.0;
    sc[15] = 16.0;
    rect_at(sc + MB_INST, 60, 10, 40, 40, 1, 1.0, 1.0, 1.0, 0, 150.0, 300.0);
    sc[MB_INST + 12] = 0.0;
    sc[MB_INST + 13] = 2048.0;
    sc[MB_INST + 14] = 16.0;
    sc[MB_INST + 15] = 16.0;
    glass_forget();
    reset_counters(test_fb);
    gl_present(sc, 2, 0.0, 0.0, 0.0);
    unsigned char *px = pixels_of_fb(test_fb);
    size_t row = (size_t)(fb_h - 1 - 60) * (size_t)fb_w * 4;
    int r0 = px[row + 60 * 4], r1 = px[row + 160 * 4];
    CHECK(abs(r0 - 200) <= 2);
    CHECK(abs(r1 - 90) <= 2);
    free(px);
    CHECK(glGetError() == GL_NO_ERROR);

    glDeleteTextures(1, &atlas);
    glDeleteTextures(1, &catlas);
    sim_max_2d = sim_max_3d = sim_reject_3d_over = 0;
    atlas = saved_atlas;
    catlas = saved_catlas;
    memcpy(gl_atlas_tex_side, saved_tex_side, sizeof saved_tex_side);
    memcpy(gl_atlas_written_plots, saved_plots, sizeof saved_plots);
    gl_atlas_side[0] = saved_side0;
    gl_atlas_side[1] = saved_side1;
    gl_atlas_have[0] = saved_have0;
    gl_atlas_have[1] = saved_have1;
    gl_atlas_fail_most[0] = saved_fail0;
    gl_atlas_fail_most[1] = saved_fail1;
    printf("gles_render: atlas_size_fallback_and_gfxstream_2048_multipage ok\n");
  }

  // N) programs made as frames first need them, kept in the binary cache, loaded from it as a context is set up again;
  //    off-clip geometry compacted out of the frame without changing a pixel
  SEG(lazy_first_frame) {
    sim_max_2d = sim_max_3d = sim_reject_3d_over = 0;
    size_t nb = (size_t)fb_w * (size_t)fb_h * 4;
    gl_set_prog_cache_dir(NULL);
    gl_setup();
    int none = 1;
    for (int k = 0; k < MB_PROGS; k++) none &= progs[k].p == 0;
    CHECK(none && prog_flat == 0 && prog_rect == 0 && post == 0 && ad_prog == 0 && veil_prog == 0);
    float sc[2 * MB_INST];
    rect_at(sc, 10, 10, 60, 40, 0, 0.9, 0.3, 0.2, 0, 150.0, 300.0);
    // (wholly past its clip, 0..150 x 0..300: culled, groups.h)
    rect_at(sc + MB_INST, 500, 20, 30, 30, 0, 0.1, 0.8, 0.1, 0, 150.0, 300.0);
    shader_compiles = 0;
    glass_forget();
    reset_counters(test_fb);
    gl_present(sc, 2, 0.95, 0.95, 0.96);
    CHECK(kept_count == 1);
    // (a plain rect's program and the vertex shader it shares, nothing of glass or the passes)
    CHECK(shader_compiles >= 1 && shader_compiles <= 3);
    CHECK(progs[MB_PROG_FROSTED].p == 0 && progs[MB_PROG_LIQUID_MERGED].p == 0 && progs[MB_PROG_LIQUID_SINGLE].p == 0 &&
          progs[MB_PROG_LIQUID_PLAIN].p == 0 &&
          progs[MB_PROG_LENS].p == 0 && post == 0 && ad_prog == 0);
    // (nor the adaptive ink's: a frame that draws none of them never needs them)
    CHECK(progs[MB_PROG_UI_AD].p == 0);
    unsigned char *with_off = pixels_of_fb(test_fb);
    epoxy_glBindFramebuffer(GL_FRAMEBUFFER, test_fb);
    glass_forget();
    gl_present(sc, 1, 0.95, 0.95, 0.96);
    CHECK(kept_count == 1);
    unsigned char *without = pixels_of_fb(test_fb);
    epoxy_glBindFramebuffer(GL_FRAMEBUFFER, test_fb);
    CHECK(memcmp(with_off, without, nb) == 0);
    free(without);
    printf("gles_render: lazy_first_frame_and_offclip_compaction ok (%d shaders)\n", shader_compiles);

    // Cold tiny splash-like frame (plain ground + large rounded rect, <= MB_TINY_FRAME_PIECES): compiles only
    // MB_PROG_UI (no synchronous prog_rect / prog_flat compile on frame 0), yet draws byte-identical to a frame
    // where prog_rect and prog_flat are compiled and active.
    {
      gl_set_prog_cache_dir(NULL);
      gl_setup();
      float splash[2 * MB_INST];
      rect_at(splash, 0, 0, 150, 300, 0, 0.96, 0.95, 0.94, 0, 150.0, 300.0);
      rect_at(splash + MB_INST, 10, 20, 130, 180, 16, 0.14, 0.15, 0.17, 0, 150.0, 300.0);
      shader_compiles = 0;
      glass_forget();
      reset_counters(test_fb);
      gl_present(splash, 2, 0.96, 0.95, 0.94);
      CHECK(prog_rect == 0 && prog_flat == 0 && progs[MB_PROG_UI].p != 0);
      CHECK(shader_compiles == 2);
      unsigned char *tiny_px = pixels_of_fb(test_fb);
      epoxy_glBindFramebuffer(GL_FRAMEBUFFER, test_fb);
      // Now compile prog_rect and prog_flat explicitly via a > MB_TINY_FRAME_PIECES frame and re-render the exact
      // same splash scene; pixels must match to the byte.
      float big[20 * MB_INST];
      memcpy(big, splash, sizeof splash);
      // Distinct from clear color so leading clear-rect elision keeps big[0] to exercise prog_flat banding
      big[8] = 0.90;
      for (int k = 2; k < 20; k++) {
        rect_at(big + k * MB_INST, 0, 0, 1, 1, 0, 0.96, 0.95, 0.94, 0, 150.0, 300.0);
      }
      glass_forget();
      gl_present(big, 20, 0.96, 0.95, 0.94);
      CHECK(prog_rect != 0 && prog_flat != 0);
      glass_forget();
      gl_present(splash, 2, 0.96, 0.95, 0.94);
      unsigned char *fast_px = pixels_of_fb(test_fb);
      epoxy_glBindFramebuffer(GL_FRAMEBUFFER, test_fb);
      CHECK(memcmp(tiny_px, fast_px, nb) == 0);
      free(tiny_px);
      free(fast_px);
      printf("gles_render: tiny_splash_frame_skips_aux_program_compiles ok\n");
    }

    char dir[] = "/tmp/gles_render_test_progs.XXXXXX";
    if (mkdtemp(dir)) {
      gl_set_prog_cache_dir(dir);
      gl_setup();
      if (prog_bin_capable()) {
        int stores = prog_cache_stores;
        glass_forget();
        gl_present(sc, 2, 0.95, 0.95, 0.96);
        CHECK(prog_cache_stores > stores);
        int files = 0;
        DIR *d = opendir(dir);
        for (struct dirent *e; d && (e = readdir(d));)
          if (strstr(e->d_name, ".glbin")) files++;
        if (d) closedir(d);
        CHECK(files == prog_cache_stores - stores);
        unsigned char *compiled = pixels_of_fb(test_fb);
        epoxy_glBindFramebuffer(GL_FRAMEBUFFER, test_fb);
        CHECK(memcmp(compiled, with_off, nb) == 0);
        // a new start: the programs loaded from the cache as the context is set up, none compiled for its frames
        int hits = prog_cache_hits;
        shader_compiles = 0;
        gl_setup();
        CHECK(prog_cache_hits > hits && shader_compiles == 0);
        glass_forget();
        gl_present(sc, 2, 0.95, 0.95, 0.96);
        CHECK(shader_compiles == 0);
        unsigned char *cached = pixels_of_fb(test_fb);
        epoxy_glBindFramebuffer(GL_FRAMEBUFFER, test_fb);
        CHECK(memcmp(cached, compiled, nb) == 0);
        // a file cut short (a write that never ended): dropped and compiled again, never a program that fails
        d = opendir(dir);
        char path[700];
        int cut = 0;
        for (struct dirent *e; d && (e = readdir(d));) {
          if (!strstr(e->d_name, ".glbin")) continue;
          snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
          if (truncate(path, 7) == 0) cut++;
        }
        if (d) closedir(d);
        CHECK(cut == files);
        shader_compiles = 0;
        gl_setup();
        CHECK(shader_compiles == 0);
        glass_forget();
        gl_present(sc, 2, 0.95, 0.95, 0.96);
        CHECK(shader_compiles >= 1);
        unsigned char *again = pixels_of_fb(test_fb);
        epoxy_glBindFramebuffer(GL_FRAMEBUFFER, test_fb);
        CHECK(memcmp(again, compiled, nb) == 0);
        free(again);
        free(cached);
        free(compiled);
        printf("gles_render: program_binary_cache_roundtrip ok (%d stored)\n", files);
      } else {
        printf("gles_render: program_binary_cache_roundtrip skipped (no program binary formats)\n");
      }
      DIR *d = opendir(dir);
      char path[700];
      for (struct dirent *e; d && (e = readdir(d));) {
        if (e->d_name[0] == '.') continue;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        unlink(path);
      }
      if (d) closedir(d);
      rmdir(dir);
      gl_set_prog_cache_dir(NULL);
    }
    free(with_off);
    CHECK(glGetError() == GL_NO_ERROR);
  }

  // 15) Wave H4: bare adaptive words (slot 23 below 0: one box a text, glass_damage.h mb_bare_text_box) inked over what
  //     is behind their box and held over time (veil), read from a donor's capture (the scroll edge before a liquid
  //     capsule) rather than widening the capsule's own, and several parts of a frame drawn in one pass
  //     (draw_into_rects) the same to the byte as the frame drawn whole.
  SEG(bare_text_veil) {
    sim_max_2d = sim_max_3d = sim_reject_3d_over = 0;
    fb_w = 300;
    fb_h = 600;
    cur_w = 150.0;
    cur_h = 300.0;
    cur_scale = 2.0;
    offscreen = 0;
    target_fb = test_fb;
    canvas_lost();
    glass_forget();
    gl_adaptive_reset();
    lookahead_force_off = 0;
    // a glyph: 16 x 16 texels covered whole at the words' atlas's corner
    {
      unsigned char cover[16 * 16];
      memset(cover, 255, sizeof cover);
      glActiveTexture(GL_TEXTURE0);
      glBindTexture(GL_TEXTURE_2D_ARRAY, atlas);
      gl_atlas_sub(0, 0, 0, 16, 16, cover);
    }
    enum { G_N = 8 };
    float sc[G_N * MB_INST];
    int n = 0;
    rect_at(sc + n++ * MB_INST, 0, 0, 150, 300, 0, 1.0, 1.0, 1.0, 0, 150.0, 300.0);   // 0 white page
    rect_at(sc + n++ * MB_INST, 0, 0, 150, 90, 0, 0.02, 0.02, 0.03, 0, 150.0, 300.0);  // 1 dark band under the bar
    rect_at(sc + n * MB_INST, 0, 0, 150, 80, 5, 0.0, 0.0, 0.0, -1, 150.0, 300.0);      // 2 scroll edge: the donor
    sc[n * MB_INST + 6] = 1.0;
    sc[n * MB_INST + 7] = 4.0;
    sc[n * MB_INST + 11] = 0.0;
    sc[n * MB_INST + 15] = 1.0;
    sc[n * MB_INST + 22] = -1.0;
    n++;
    rect_at(sc + n * MB_INST, 100, 20, 40, 30, 6, 1.0, 1.0, 1.0, -2, 150.0, 300.0);    // 3 a liquid capsule
    sc[n * MB_INST + 4] = 15.0;
    sc[n * MB_INST + 6] = 1.0;
    sc[n * MB_INST + 7] = 2.0;
    sc[n * MB_INST + 11] = 0.404;
    sc[n * MB_INST + 15] = 1.0;
    sc[n * MB_INST + 21] = 4.0;
    n++;
    int glyph = n;
    rect_at(sc + n * MB_INST, 20, 30, 16, 16, 7, 0.10, 0.10, 0.12, 0, 150.0, 300.0);  // 4 bare adaptive words
    sc[n * MB_INST + 6] = 7.0;                                                          // (whose: bare_text_who)
    sc[n * MB_INST + 12] = 0.0;
    sc[n * MB_INST + 13] = 0.0;
    sc[n * MB_INST + 14] = 16.0;
    sc[n * MB_INST + 15] = 16.0;
    sc[n * MB_INST + 21] = 28.0;
    sc[n * MB_INST + 22] = 38.0;
    sc[n * MB_INST + 23] = -(8.0 * 4096.0 + 8.0);
    n++;
    rect_at(sc + n++ * MB_INST, 10, 150, 20, 20, 0, 0.9, 0.1, 0.1, 0, 150.0, 300.0);  // 5, 6 two marks far apart
    rect_at(sc + n++ * MB_INST, 100, 250, 20, 20, 0, 0.9, 0.1, 0.1, 0, 150.0, 300.0);
    CHECK(n <= G_N);
    int veil_before = veil_updates;
    gl_present(sc, n, 1.0, 1.0, 1.0);
    // (the box decoded as ui packs it; the slot the host gave the words in their place)
    float cx, cy, hx, hy;
    mb_bare_text_boxf(fbuf + (size_t)glyph * MB_INST, &cx, &cy, &hx, &hy);
    CHECK(cx == 28.0f && cy == 38.0f && hx == 8.0f && hy == 8.0f);
    CHECK(fbuf[(size_t)glyph * MB_INST + 6] == -1.0f && veil_slots[0].who == 7.0f);
    CHECK(veil_updates == veil_before + 1 && veil_prog != 0 && veil_tex[0] != 0);
    // (the donor: the words served by the scroll edge's capture, the capsule's own not widened to them)
    compute_donor_plan(fbuf, n, 150.0f, 300.0f, 2.0f);
    const int *dof = active_donor_of();
    CHECK(dof && dof[glyph] == -1 && donor_delegated_count == 1 && is_donor_elig_tid(-1));
    {
      Grab own, widened;
      CHECK(grab_of_with_donors(&own, fbuf, 3, 4, n, dof) && grab_of(&widened, fbuf, 3, 4, n));
      CHECK(own.w < widened.w && widened.px0 <= 2 * 20);
    }
    // (dark words over the dark band: their one ink turned to the light side of grey)
    unsigned char *px = pixels_of_fb(test_fb);
    size_t at = ((size_t)(fb_h - 1 - 76) * (size_t)fb_w + 56) * 4;
    CHECK(px[at] > 160 && px[at + 1] > 160 && px[at + 2] > 160);
    free(px);
    // (the band turned light: the words' side of grey eased back to dark over the next frames, held, not flipped)
    sc[1 * MB_INST + 8] = sc[1 * MB_INST + 9] = sc[1 * MB_INST + 10] = 0.97;
    gl_present(sc, n, 1.0, 1.0, 1.0);
    CHECK(gl_adaptive_settling());
    for (int k = 0; k < 120; k++) gl_present(sc, n, 1.0, 1.0, 1.0);
    px = pixels_of_fb(test_fb);
    CHECK(px[at] < 90 && px[at + 1] < 90 && px[at + 2] < 90);
    free(px);
    printf("gles_render: bare_text_veil_and_donor ok (veil passes=%d)\n", veil_updates - veil_before);

    // two parts far apart drawn in one pass: one upload of the frame, the canvas as the frame drawn whole
    gl_present(sc, n, 1.0, 1.0, 1.0);
    sc[5 * MB_INST + 8] = 0.1;
    sc[5 * MB_INST + 9] = 0.8;
    sc[6 * MB_INST + 8] = 0.1;
    sc[6 * MB_INST + 9] = 0.8;
    reset_counters(test_fb);
    gl_dirty_add(8, 148, 24, 24);
    gl_dirty_add(98, 248, 24, 24);
    gl_present(sc, n, 1.0, 1.0, 1.0);
    CHECK(inst_uploads == 1);
    CHECK(surface_as_fresh(test_fb));
    {
      int r1[4] = {0, 0, 10, 10}, r2[2][4] = {{0, 0, 10, 10}, {200, 300, 10, 10}};
      Grab g;
      memset(&g, 0, sizeof g);
      g.px0 = 195; g.pb0 = 295; g.w = 10; g.h = 10;
      CHECK(!grab_in_rect(&g, r1) && grab_in_any_rect(&g, (const int (*)[4])r2, 2) && grab_in_any_rect(&g, NULL, -1));
      float b[MB_INST];
      memset(b, 0, sizeof b);
      b[0] = 10; b[1] = 10; b[2] = 10; b[3] = 10; b[18] = 150; b[19] = 300;
      CHECK(inst_in_px_rect(b, 2.0f, 2.0f, 0, 0, 30, 30) && !inst_in_px_rect(b, 2.0f, 2.0f, 50, 50, 80, 80));
      b[32] = 0.5f;
      CHECK(inst_in_px_rect(b, 2.0f, 2.0f, 50, 50, 80, 80));
    }
    printf("gles_render: draw_into_rects_one_pass ok\n");

    // the binary cache's directory: the same said again changes nothing, one too long is none, never a shortened path
    {
      char dir[512];
      gl_set_prog_cache_dir("/tmp/invar-h4-cache");
      CHECK(prog_cache_dir_copy(dir) && strcmp(dir, "/tmp/invar-h4-cache") == 0);
      char longp[700];
      memset(longp, 'a', sizeof longp - 1);
      longp[0] = '/';
      longp[sizeof longp - 1] = '\0';
      gl_set_prog_cache_dir(longp);
      CHECK(!prog_cache_dir_copy(dir));
      gl_set_prog_cache_dir(NULL);
      CHECK(!prog_cache_dir_copy(dir));
      // (the programs made ahead fenced off as the surface goes: the thread's generation no longer wanted, the rest
      // made ahead again once a frame is drawn)
      pthread_mutex_lock(&ahead_mu);
      unsigned gen = ahead_gen;
      pthread_mutex_unlock(&ahead_mu);
      CHECK(gl_progs_ahead_live(gen));
      gl_progs_ahead_fence();
      CHECK(!gl_progs_ahead_live(gen) && __atomic_load_n(&ahead_rearm, __ATOMIC_ACQUIRE) == 1);
      gl_present(sc, n, 1.0, 1.0, 1.0);
      CHECK(__atomic_load_n(&ahead_rearm, __ATOMIC_ACQUIRE) == 0);
      // Foreground (!offscreen) present updates ahead_last_frame_end_ns / ahead_busy_until_ns and leaves
      // ahead_in_frame == 0; offscreen present leaves the foreground gate untouched.
      ahead_reset();
      int saved_offscreen = offscreen;
      offscreen = 1;
      gl_present(sc, n, 1.0, 1.0, 1.0);
      pthread_mutex_lock(&ahead_mu);
      CHECK(ahead_in_frame == 0 && ahead_last_frame_end_ns == 0 && ahead_busy_until_ns == 0);
      pthread_mutex_unlock(&ahead_mu);
      offscreen = 0;
      gl_present(sc, n, 1.0, 1.0, 1.0);
      pthread_mutex_lock(&ahead_mu);
      CHECK(ahead_in_frame == 0 && ahead_last_frame_end_ns != 0 &&
            ahead_busy_until_ns == ahead_last_frame_end_ns + MB_AHEAD_IDLE_YIELD_NS);
      pthread_mutex_unlock(&ahead_mu);
      offscreen = saved_offscreen;
      // Exercise gl_progs_ahead() binary-cache hit path (prog_cache_load before link_source).
      if (prog_bin_capable()) {
        char adir[] = "/tmp/gles_render_ahead_cache.XXXXXX";
        if (mkdtemp(adir)) {
          gl_set_prog_cache_dir(adir);
          ahead_reset();
          pthread_mutex_lock(&ahead_mu);
          // Leave only MB_SLOT_FLAT unclaimed so the cache-hit test stays fast on software llvmpipe.
          ahead_claimed = slots_all() & ~(1u << MB_SLOT_FLAT);
          unsigned agen = ahead_gen;
          pthread_mutex_unlock(&ahead_mu);
          int made1 = gl_progs_ahead(agen);
          CHECK(made1 == 1);
          GLuint p1 = ahead_take(MB_SLOT_FLAT);
          CHECK(p1 != 0);
          if (p1) glDeleteProgram(p1);
          // Second pass with same cache dir must hit prog_cache_load with 0 shader compiles.
          ahead_reset();
          pthread_mutex_lock(&ahead_mu);
          ahead_claimed = slots_all() & ~(1u << MB_SLOT_FLAT);
          agen = ahead_gen;
          pthread_mutex_unlock(&ahead_mu);
          int hits0 = __atomic_load_n(&prog_cache_hits, __ATOMIC_RELAXED);
          shader_compiles = 0;
          int made2 = gl_progs_ahead(agen);
          CHECK(made2 == 1 && shader_compiles == 0 &&
                __atomic_load_n(&prog_cache_hits, __ATOMIC_RELAXED) > hits0);
          GLuint p2 = ahead_take(MB_SLOT_FLAT);
          CHECK(p2 != 0);
          if (p2) glDeleteProgram(p2);
          gl_set_prog_cache_dir(NULL);
          DIR *ad = opendir(adir);
          for (struct dirent *e; ad && (e = readdir(ad));) {
            if (e->d_name[0] == '.') continue;
            char ap[700];
            snprintf(ap, sizeof ap, "%s/%s", adir, e->d_name);
            unlink(ap);
          }
          if (ad) closedir(ad);
          rmdir(adir);
        }
      }
    }
    printf("gles_render: prog_cache_dir_and_ahead_fence ok\n");
    CHECK(feedback_loops == 0);
  }

  // 16) Wave H5: (a) the program groups (prog_group_of); (b) a slot's adaptive state read back to see it settled only
  //     once what is behind it has held still MB_AD_RB_HOLD_SEC, never through a scroll, fast or easing out at less
  //     than a pixel a frame; (c) the same in frames drawn (glFenceSync); (d) a run of mixed kinds drawn in one draw by
  //     a group's program (adaptive ink worked out in the vertex shader: MB_VS_ADAPTIVE) the same to the byte as one
  //     draw a kind, with a blur layer (kinds 14, 15), adaptive words, lines and tints over liquid glass, a glyph on an
  //     atlas's second page.
  SEG(wave_h5) {
    // (a) the groups
    CHECK(MB_PROGS == 7 && MB_SLOTS == 13 && slots_all() == 0x1fffu);
    for (int k = 0; k <= 4; k++) CHECK(prog_group_of(k, 0.0f, 1.0f) == MB_PROG_UI);
    CHECK(prog_group_of(9, 0.0f, 1.0f) == MB_PROG_UI && prog_group_of(10, 0.0f, 1.0f) == MB_PROG_UI);
    CHECK(prog_group_of(16, 0.0f, 1.0f) == MB_PROG_UI && prog_group_of(17, 0.0f, 1.0f) == MB_PROG_UI &&
          prog_group_of(2, 6.0f, 1.0f) == MB_PROG_UI);
    CHECK(prog_group_of(12, 0.0f, 1.0f) == MB_PROG_UI && prog_group_of(14, 3.0f, 1.0f) == MB_PROG_UI &&
          prog_group_of(15, 0.0f, 1.0f) == MB_PROG_UI);
    CHECK(prog_group_of(1, -5.0f, 1.0f) == MB_PROG_UI && prog_group_of(3, 7.0f, 1.0f) == MB_PROG_UI &&
          prog_group_of(4, -1.0f, 1.0f) == MB_PROG_UI && prog_group_of(0, 6.0f, 1.0f) == MB_PROG_UI);
    CHECK(prog_group_of(7, 0.0f, 1.0f) == MB_PROG_UI_AD && prog_group_of(7, -33000.0f, 1.0f) == MB_PROG_UI_AD &&
          prog_group_of(7, 40.0f, 1.0f) == MB_PROG_UI_AD);
    CHECK(prog_group_of(10, 40.0f, 1.0f) == MB_PROG_UI_AD && prog_group_of(10, -12.0f, 1.0f) == MB_PROG_UI_AD);
    CHECK(prog_group_of(0, -1.0f, 1.0f) == MB_PROG_UI_AD && prog_group_of(2, -2.0f, 1.0f) == MB_PROG_UI_AD);
    CHECK(prog_group_of(11, 0.0f, 1.0f) == MB_PROG_UI && prog_group_of(11, 30.0f, 1.0f) == MB_PROG_UI_AD &&
          prog_group_of(11, -30.0f, 1.0f) == MB_PROG_UI_AD);
    CHECK(prog_group_of(18, 0.0f, 1.0f) == MB_PROG_UI && prog_group_of(18, 30.0f, 1.0f) == MB_PROG_UI_AD &&
          prog_group_of(18, -30.0f, 1.0f) == MB_PROG_UI_AD);
    CHECK(prog_group_of(5, 0.0f, 1.0f) == MB_PROG_FROSTED && prog_group_of(5, -1.0f, 1.0f) == MB_PROG_FROSTED);
    CHECK(prog_group_of(6, 12.0f, 1.0f) == MB_PROG_LIQUID_MERGED && prog_group_of(6, 0.0f, 1.0f) == MB_PROG_LIQUID_PLAIN &&
          prog_group_of(6, -1.0f, 1.0f) == MB_PROG_LIQUID_PLAIN && prog_group_of(13, 0.0f, 1.0f) == MB_PROG_LIQUID_SINGLE);
    // (a single liquid clear enough to carry a droplet, its alpha at most 0.105 (the shader's regMix 0 there), with
    // the droplet's program; one past it with the plain one; merged ones whatever their alpha in the merged one)
    CHECK(prog_group_of(6, 0.0f, 0.105f) == MB_PROG_LIQUID_SINGLE && prog_group_of(6, 0.0f, 0.0f) == MB_PROG_LIQUID_SINGLE &&
          prog_group_of(6, 0.0f, 0.1051f) == MB_PROG_LIQUID_PLAIN && prog_group_of(6, -1.0f, 0.404f) == MB_PROG_LIQUID_PLAIN);
    CHECK(prog_group_of(6, 12.0f, 0.05f) == MB_PROG_LIQUID_MERGED && prog_group_of(13, 0.0f, 0.05f) == MB_PROG_LIQUID_SINGLE);
    gl_liquid_plain_off = 1;
    CHECK(prog_group_of(6, 0.0f, 0.404f) == MB_PROG_LIQUID_SINGLE);
    gl_liquid_plain_off = 0;
    CHECK(prog_group_of(8, 0.0f, 1.0f) == MB_PROG_LENS);
    // (each group's head: the kinds it can draw, the adaptive vertex shader where it inks or samples liquid state)
    for (int g = 0; g < MB_PROGS; g++) {
      char head[MB_FS_HEAD];
      prog_src ps = prog_src_of(g, head, sizeof head);
      int ad = g == MB_PROG_UI_AD;
      int gls = g == MB_PROG_LIQUID_SINGLE || g == MB_PROG_LIQUID_PLAIN || g == MB_PROG_LIQUID_MERGED;
      int want_vs = gls ? 3 : (ad ? 1 : 0);
      const char *want_def = gls ? "MB_VS_ADAPTIVE 2" : (ad ? "MB_VS_ADAPTIVE 1" : "MB_VS_ADAPTIVE 0");
      CHECK(strlen(head) < sizeof head - 1 && strstr(head, "#define MB_HAS(K)") && ps.fs_body == FS && ps.vs_body == VS);
      CHECK(ps.vs == want_vs && strstr(ps.vs_head, want_def));
      CHECK(strstr(head, g == MB_PROG_LIQUID_SINGLE ? "MB_HAS_DROPLET 1" : "MB_HAS_DROPLET 0"));
      // (the plain liquid the single's own shader, ONE_KIND 13, with no droplet)
      if (g == MB_PROG_LIQUID_PLAIN || g == MB_PROG_LIQUID_SINGLE) CHECK(strstr(head, "#define ONE_KIND 13\n"));
    }
    printf("gles_render: program_groups ok\n");

    // (b) the read back of one slot's state, frame by frame at 120 Hz
    {
      gl_adaptive_reset();
      float g6[MB_INST];
      memset(g6, 0, sizeof g6);
      g6[0] = 20; g6[1] = 20; g6[2] = 60; g6[3] = 30; g6[5] = 6; g6[7] = 2; g6[8] = g6[9] = g6[10] = 1.0f;
      g6[11] = 0.404f; g6[14] = -1.0f; g6[20] = -5.0f;
      Grab gm;
      memset(&gm, 0, sizeof gm);
      gl_ad_pend out[MB_ADAPTIVE_MAX];
      uint64_t serial = 1000;
      const double dt = 1.0 / 120.0;
      int n = ad_collect_and_match(g6, 0, 1, 1, &gm, 1, 0ull, dt, serial++, out);
      CHECK(n == 1 && out[0].is_new && !out[0].track_rb);
      int sid = out[0].sid, reads = 0, updates = 0;
      // fast: what is behind it moved every frame (the first move, after it settled new, read back at once:
      // ad_rb_at_change; none after)
      for (int f = 0; f < 30; f++) {
        g6[1] += 1.0f;
        n = ad_collect_and_match(g6, 0, 1, 1, &gm, 1, 0ull, dt, serial++, out);
        updates += n;
        for (int i = 0; i < n; i++) reads += out[i].track_rb;
      }
      CHECK(updates == 30 && reads == 1 && out[0].sid == sid);
      // easing out: a pixel every third frame, the frames between still (16.7 ms at most), the last a move
      updates = reads = 0;
      for (int f = 0; f < 30; f++) {
        int moved = f % 3 == 2;
        if (moved) g6[1] += 0.5f;
        n = ad_collect_and_match(g6, 0, 1, 1, &gm, moved, 0ull, dt, serial++, out);
        updates += n;
        for (int i = 0; i < n; i++) reads += out[i].track_rb;
      }
      CHECK(updates == 30 && reads == 0);
      // stopped: read back from the first frame 60 ms and more after the last move (the 8th: 66.7 ms), not before
      int first_read = 0;
      for (int f = 1; f <= 12; f++) {
        n = ad_collect_and_match(g6, 0, 1, 1, &gm, 0, 0ull, dt, serial++, out);
        CHECK(n == 1);
        if (n == 1 && out[0].track_rb && !first_read) first_read = f;
        if (f < 8) CHECK(n == 1 && !out[0].track_rb);
        else CHECK(n == 1 && out[0].track_rb);
      }
      CHECK(first_read == 8);
      // its read back seen settled (ad_poll_readbacks): no update more, the frame not settling
      ad_conv_serial[sid] = serial - 1;
      n = ad_collect_and_match(g6, 0, 1, 1, &gm, 0, 0ull, dt, serial, out);
      CHECK(n == 0 && ad_slots[sid].settle_left == 0.0);
      ad_finalize_frame(1, serial++);
      CHECK(gl_adaptive_settling() == 0);
      // a move after it settled: its update read back at once (ad_rb_at_change); a frame 65 ms long after it: read back;
      // a move after that: read back at once again (it held still 65 ms); one of 0.42 s and past: settled by time,
      // nothing to read back for (no update follows it)
      g6[1] += 1.0f;
      n = ad_collect_and_match(g6, 0, 1, 1, &gm, 1, 0ull, dt, serial++, out);
      CHECK(n == 1 && out[0].track_rb);
      n = ad_collect_and_match(g6, 0, 1, 1, &gm, 0, 0ull, 0.065, serial++, out);
      CHECK(n == 1 && out[0].track_rb);
      g6[1] += 1.0f;
      n = ad_collect_and_match(g6, 0, 1, 1, &gm, 1, 0ull, dt, serial++, out);
      CHECK(n == 1 && out[0].track_rb);
      n = ad_collect_and_match(g6, 0, 1, 1, &gm, 0, 0ull, 0.5, serial++, out);
      CHECK(n == 1 && !out[0].track_rb && ad_slots[sid].settle_left == 0.0);
      n = ad_collect_and_match(g6, 0, 1, 1, &gm, 0, 0ull, dt, serial++, out);
      CHECK(n == 0);
      // exactly 60 ms still: read back; a frame of no time: never
      CHECK(ad_rb_wanted(0, 0, 0.404f, MB_AD_SETTLE_SEC - 0.06, 0.06) == 1);
      CHECK(ad_rb_wanted(0, 0, 0.404f, MB_AD_SETTLE_SEC - 0.059, 1.0 / 120.0) == 0);
      CHECK(ad_rb_wanted(0, 0, 0.404f, 0.0, 0.0) == 0 && ad_rb_wanted(0, 0, 0.404f, 0.0, 0.5) == 0);
      // new, changed, too opaque to ease: never
      CHECK(ad_rb_wanted(1, 0, 0.404f, 0.0, dt) == 0 && ad_rb_wanted(0, 1, 0.404f, 0.0, dt) == 0 &&
            ad_rb_wanted(0, 0, 0.88f, 0.0, dt) == 0);
      // a change read back at once only after at least 60 ms since the slot last changed: never 59 ms after a change,
      // nor new or too opaque
      CHECK(ad_rb_at_change(0, 1, 0.404f, dt, 0.1) == 1);
      CHECK(ad_rb_at_change(0, 1, 0.404f, dt, 0.06) == 1);
      CHECK(ad_rb_at_change(0, 1, 0.404f, dt, 0.059) == 0);
      CHECK(ad_rb_at_change(1, 1, 0.404f, dt, 0.1) == 0 && ad_rb_at_change(0, 1, 0.88f, dt, 0.1) == 0 &&
            ad_rb_at_change(0, 0, 0.404f, dt, 0.1) == 0 && ad_rb_at_change(0, 1, 0.404f, 0.0, 0.1) == 0);
      // too opaque to ease: settled at once, never read back
      gl_adaptive_reset();
      g6[11] = 0.9f;
      n = ad_collect_and_match(g6, 0, 1, 1, &gm, 1, 0ull, dt, serial++, out);
      g6[1] += 1.0f;
      n = ad_collect_and_match(g6, 0, 1, 1, &gm, 1, 0ull, dt, serial++, out);
      CHECK(n == 1 && !out[0].track_rb && ad_slots[out[0].sid].settle_left == 0.0);
      gl_adaptive_reset();
    }
    printf("gles_render: adaptive_readback_held_still_60ms ok\n");

    // (c) the same drawn: an adaptive liquid capsule over a dark band that scrolls, fast, then easing out, then still
    {
      fb_w = 300;
      fb_h = 600;
      cur_w = 150.0;
      cur_h = 300.0;
      cur_scale = 2.0;
      target_fb = test_fb;
      gl_set_fixed_dt(1.0 / 120.0);
      float cs[3 * MB_INST];
      rect_at(cs, 0, 0, 150, 300, 0, 1.0, 1.0, 1.0, 0, 150.0, 300.0);
      rect_at(cs + MB_INST, 0, 30, 150, 24, 0, 0.05, 0.05, 0.06, 0, 150.0, 300.0);
      rect_at(cs + 2 * MB_INST, 15, 20, 120, 80, 6, 253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0, -70, 150.0, 300.0);
      cs[2 * MB_INST + 4] = 20.0; cs[2 * MB_INST + 6] = 1.0; cs[2 * MB_INST + 7] = 2.0;
      cs[2 * MB_INST + 11] = 0x67 / 255.0; cs[2 * MB_INST + 13] = 10.0; cs[2 * MB_INST + 14] = -1.0;
      cs[2 * MB_INST + 15] = 1.0;
      glass_forget();
      gl_adaptive_reset();
      gl_present(cs, 3, 1.0, 1.0, 1.0);
      int sid = -1;
      for (int i = 0; i < MB_ADAPTIVE_MAX; i++)
        if (ad_slots[i].active) sid = i;
      CHECK(sid >= 0);
      uint64_t settle0 = sid >= 0 ? ad_slots[sid].settle_serial : 0;
      fences_made = 0;
      for (int f = 0; f < 20; f++) {
        cs[MB_INST + 1] += 1.0;
        gl_present(cs, 3, 1.0, 1.0, 1.0);
      }
      int fast_fences = fences_made;
      uint64_t settle1 = sid >= 0 ? ad_slots[sid].settle_serial : 0;
      fences_made = 0;
      for (int f = 0; f < 30; f++) {
        if (f % 3 == 2) cs[MB_INST + 1] += 0.5;
        gl_present(cs, 3, 1.0, 1.0, 1.0);
      }
      int slow_fences = fences_made;
      uint64_t settle2 = sid >= 0 ? ad_slots[sid].settle_serial : 0;
      fences_made = 0;
      int still_fences_7 = 0, settled_at = 0;
      for (int f = 1; f <= 80; f++) {
        gl_present(cs, 3, 1.0, 1.0, 1.0);
        if (f == 7) still_fences_7 = fences_made;
        if (!settled_at && !gl_adaptive_settling()) settled_at = f;
      }
      // (the band's moves reached the slot: each set it settling again)
      CHECK(settle1 > settle0 && settle2 > settle1);
      CHECK(fast_fences == 1 && slow_fences == 0 && still_fences_7 == 0);
      CHECK(fences_made >= 1 && settled_at > 7);
      CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
      printf("gles_render: adaptive_readback_scroll_fences ok (fast=%d slow=%d still7=%d still=%d settled at frame %d)\n",
             fast_fences, slow_fences, still_fences_7, fences_made, settled_at);
    }

    // (c2) two adaptive liquid capsules, a dark line in each, over a light page; what is behind the first alone changes
    //      frame after frame, so each pass eases its slot alone (ad_run_updates_batch) and the second's state is kept
    //      by the pass's copy of the states: on a tiler whose discards outlast a copy (sim_sticky_discard) as on
    //      llvmpipe, the second's line stays dark. (A discard before that copy left the second's texel what the tiles
    //      last held, a light page read as a dark backdrop's state: light ink on light glass, a frame at a time.)
    {
      fb_w = 300;
      fb_h = 600;
      cur_w = 150.0;
      cur_h = 300.0;
      cur_scale = 2.0;
      target_fb = test_fb;
      gl_set_fixed_dt(1.0 / 120.0);
      int f0 = failed;
      enum { K_N = 6 };
      float ks[K_N * MB_INST];
      rect_at(ks, 0, 0, 150, 300, 0, 0.96, 0.95, 0.94, 0, 150.0, 300.0);
      rect_at(ks + MB_INST, 0, 30, 150, 24, 0, 0.80, 0.80, 0.80, 0, 150.0, 300.0);  // (behind the first: what changes)
      for (int c = 0; c < 2; c++) {
        double y = 20.0 + 140.0 * c;
        float *g = ks + (2 + 2 * c) * MB_INST, *ink = g + MB_INST;
        rect_at(g, 15, y, 120, 80, 6, 253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0, -70 - c, 150.0, 300.0);
        g[4] = 20.0; g[6] = 1.0; g[7] = 2.0;
        g[11] = 0x67 / 255.0; g[13] = 10.0; g[14] = -1.0; g[15] = 1.0;
        rect_at(ink, 55, y + 30, 24, 20, 10, 0.14, 0.15, 0.17, 0, 150.0, 300.0);
        ink[4] = 6.0;
        ink[12] = 0.1; ink[13] = 0.5; ink[14] = 0.9; ink[15] = 0.5;
        ink[21] = 75.0; ink[22] = y + 40.0; ink[23] = 40.0;
      }
      const size_t ink_at[2] = {((size_t)(fb_h - 1 - 60 * 2) * (size_t)fb_w + 67 * 2) * 4,
                                ((size_t)(fb_h - 1 - 200 * 2) * (size_t)fb_w + 67 * 2) * 4};
      int worst[2][2] = {{0, 0}, {0, 0}};
      int eased[2][2] = {{0, 0}, {0, 0}};
      const int saved_sim = sim_sticky_discard;
      for (int sim = 0; sim < 2; sim++) {
        sim_sticky_discard = sim;
        sim_discarded_n = 0;
        ks[MB_INST + 8] = ks[MB_INST + 9] = ks[MB_INST + 10] = 0.80f;
        glass_forget();
        gl_adaptive_reset();
        gl_present(ks, K_N, 0.96, 0.95, 0.94);
        int sid[2] = {-1, -1};
        for (int i = 0; i < MB_ADAPTIVE_MAX; i++)
          if (ad_slots[i].active) sid[ad_slots[i].cy > 130.0f] = i;
        CHECK(sid[0] >= 0 && sid[1] >= 0 && sid[0] != sid[1]);
        if (sid[0] < 0 || sid[1] < 0) continue;
        uint64_t at0[2] = {ad_slots[sid[0]].updated_serial, ad_slots[sid[1]].updated_serial};
        for (int f = 0; f < 24; f++) {
          ks[MB_INST + 8] = ks[MB_INST + 9] = ks[MB_INST + 10] = (float)(0.80 + 0.02 * (f % 5));
          gl_present(ks, K_N, 0.96, 0.95, 0.94);
          unsigned char *px = pixels_of_fb(test_fb);
          for (int c = 0; c < 2; c++)
            if (px[ink_at[c]] > worst[sim][c]) worst[sim][c] = px[ink_at[c]];
          free(px);
        }
        for (int c = 0; c < 2; c++) eased[sim][c] = ad_slots[sid[c]].updated_serial > at0[c];
      }
      sim_sticky_discard = saved_sim;
      sim_discarded_n = 0;
      // (the frames did ease the first's slot and leave the second's to the copy: what the test is of)
      CHECK(eased[0][0] && !eased[0][1] && eased[1][0] && !eased[1][1]);
      CHECK(worst[0][0] < 64 && worst[0][1] < 64);
      CHECK(worst[1][0] < 64 && worst[1][1] < 64);
      CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
      printf("gles_render: adaptive_state_kept_past_discards %s (line at its lightest: %d %d, sticky discards %d %d)\n",
             failed == f0 ? "ok" : "FAILED", worst[0][0], worst[0][1], worst[1][0], worst[1][1]);
    }

    // (d) mixed kinds in one run, one draw a group, the same to the byte as one draw a kind
    {
      fb_w = 300;
      fb_h = 600;
      cur_w = 150.0;
      cur_h = 300.0;
      cur_scale = 2.0;
      target_fb = test_fb;
      gl_set_fixed_dt(1.0 / 120.0);
      const int side = gl_atlas_side_for(0);
      enum { M_N = 24 };
      float ms[M_N * MB_INST];
      int n = 0;
      rect_at(ms + n++ * MB_INST, 0, 0, 150, 300, 0, 0.98, 0.98, 0.99, 0, 150.0, 300.0);  // page (a plain rect)
      rect_at(ms + n++ * MB_INST, 0, 0, 150, 100, 0, 0.03, 0.03, 0.04, 0, 150.0, 300.0);  // dark band under glass
      rect_at(ms + n * MB_INST, 20, 120, 110, 60, 2, 0.0, 0.0, 0.0, 0, 150.0, 300.0);     // a card's shadow
      ms[n * MB_INST + 7] = 6.0;
      ms[n * MB_INST + 11] = 0.3;
      n++;
      rect_at(ms + n * MB_INST, 20, 120, 110, 60, 0, 1.0, 1.0, 1.0, 0, 150.0, 300.0);     // the card, rounded
      ms[n * MB_INST + 4] = 12.0;
      ms[n * MB_INST + 36] = ms[n * MB_INST + 37] = ms[n * MB_INST + 38] = ms[n * MB_INST + 39] = 12.0;
      n++;
      for (int gpage = 0; gpage < 2; gpage++) {                                          // glyphs, pages 0 and 1
        rect_at(ms + n * MB_INST, 30 + gpage * 20, 130, 16, 16, 1, 0.1, 0.1, 0.12, 0, 150.0, 300.0);
        ms[n * MB_INST + 14] = 16.0;
        ms[n * MB_INST + 15] = 16.0;
        ms[n * MB_INST + 13] = gpage ? (double)side : 0.0;
        n++;
      }
      rect_at(ms + n * MB_INST, 30, 160, 90, 10, 10, 0.2, 0.3, 0.9, 0, 150.0, 300.0);    // a line
      ms[n * MB_INST + 4] = 2.0;
      ms[n * MB_INST + 12] = 0.0; ms[n * MB_INST + 13] = 0.5; ms[n * MB_INST + 14] = 1.0; ms[n * MB_INST + 15] = 0.5;
      n++;
      rect_at(ms + n * MB_INST, 80, 130, 16, 16, 3, 1.0, 1.0, 1.0, 0, 150.0, 300.0);     // a colour glyph
      ms[n * MB_INST + 12] = 16384.0;
      ms[n * MB_INST + 14] = 16.0;
      ms[n * MB_INST + 15] = 16.0;
      n++;
      rect_at(ms + n * MB_INST, 20, 200, 80, 30, 2, 0.0, 0.0, 0.0, 0, 150.0, 300.0);     // a bubble's shadow, tail
      ms[n * MB_INST + 7] = 3.0; ms[n * MB_INST + 11] = 0.25; ms[n * MB_INST + 23] = -1.0;
      n++;
      rect_at(ms + n * MB_INST, 20, 200, 80, 30, 0, 0.2, 0.5, 1.0, 0, 150.0, 300.0);     // a bubble with a tail
      ms[n * MB_INST + 4] = 15.0; ms[n * MB_INST + 23] = -1.0;
      ms[n * MB_INST + 36] = ms[n * MB_INST + 37] = ms[n * MB_INST + 38] = ms[n * MB_INST + 39] = 15.0;
      n++;
      int glass = n;
      rect_at(ms + n * MB_INST, 15, 20, 120, 60, 6, 253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0, -70, 150.0, 300.0);
      ms[n * MB_INST + 4] = 20.0; ms[n * MB_INST + 6] = 1.0; ms[n * MB_INST + 7] = 2.0;
      ms[n * MB_INST + 11] = 0x67 / 255.0; ms[n * MB_INST + 13] = 10.0; ms[n * MB_INST + 14] = -1.0;
      ms[n * MB_INST + 15] = 1.0;
      n++;
      rect_at(ms + n * MB_INST, 30, 40, 16, 16, 7, 0.10, 0.10, 0.12, 0, 150.0, 300.0);   // glass's adaptive words
      ms[n * MB_INST + 14] = 16.0; ms[n * MB_INST + 15] = 16.0;
      ms[n * MB_INST + 21] = 75.0; ms[n * MB_INST + 22] = 50.0; ms[n * MB_INST + 23] = 60.0;
      n++;
      rect_at(ms + n * MB_INST, 55, 40, 24, 20, 10, 0.14, 0.15, 0.17, 0, 150.0, 300.0);  // glass's adaptive line
      ms[n * MB_INST + 4] = 3.0;
      ms[n * MB_INST + 12] = 0.1; ms[n * MB_INST + 13] = 0.5; ms[n * MB_INST + 14] = 0.9; ms[n * MB_INST + 15] = 0.5;
      ms[n * MB_INST + 21] = 75.0; ms[n * MB_INST + 22] = 50.0; ms[n * MB_INST + 23] = 60.0;
      n++;
      rect_at(ms + n * MB_INST, 90, 40, 30, 20, 0, 0.12, 0.12, 0.14, 0, 150.0, 300.0);   // glass's adaptive tint
      ms[n * MB_INST + 11] = 0.2; ms[n * MB_INST + 21] = 75.0; ms[n * MB_INST + 22] = 50.0; ms[n * MB_INST + 23] = -60.0;
      n++;
      rect_at(ms + n * MB_INST, 10, 84, 16, 12, 7, 0.10, 0.10, 0.12, 0, 150.0, 300.0);   // bare adaptive words
      ms[n * MB_INST + 6] = 9.0;
      ms[n * MB_INST + 14] = 16.0; ms[n * MB_INST + 15] = 16.0;
      ms[n * MB_INST + 21] = 18.0; ms[n * MB_INST + 22] = 90.0; ms[n * MB_INST + 23] = -(8.0 * 4096.0 + 6.0);
      n++;
      rect_at(ms + n * MB_INST, 30, 84, 40, 12, 10, 0.12, 0.12, 0.12, 0, 150.0, 300.0);  // a bare adaptive line
      ms[n * MB_INST + 4] = 1.5;
      ms[n * MB_INST + 12] = 0.0; ms[n * MB_INST + 13] = 0.5; ms[n * MB_INST + 14] = 1.0; ms[n * MB_INST + 15] = 0.5;
      ms[n * MB_INST + 23] = -40.0;
      n++;
      int blur = n;
      rect_at(ms + n * MB_INST, 20, 240, 110, 40, 14, 0, 0, 0, 0, 150.0, 300.0);          // a blur layer
      ms[n * MB_INST + 7] = 3.0;
      n++;
      rect_at(ms + n * MB_INST, 30, 250, 40, 20, 0, 0.9, 0.2, 0.2, 0, 150.0, 300.0);
      ms[n * MB_INST + 4] = 6.0;
      ms[n * MB_INST + 36] = ms[n * MB_INST + 37] = ms[n * MB_INST + 38] = ms[n * MB_INST + 39] = 6.0;
      n++;
      rect_at(ms + n * MB_INST, 80, 252, 16, 16, 1, 0.1, 0.1, 0.1, 0, 150.0, 300.0);
      ms[n * MB_INST + 14] = 16.0; ms[n * MB_INST + 15] = 16.0;
      n++;
      rect_at(ms + n * MB_INST, 20, 240, 110, 40, 15, 0, 0, 0, 0, 150.0, 300.0);
      n++;
      CHECK(n <= M_N && blur > glass);
      unsigned char *split = NULL, *grouped = NULL, *again = NULL;
      int draws[2] = {0, 0};
      // (modes: 0 one draw a kind, the single liquid with the droplet's program, 1 a group's, the single liquid with the
      // plain one, 2 a group's again in a context set up anew: gl_setup lets go of the vertex shaders of the old one, the
      // adaptive one's included, and the adaptive ink is made again)
      for (int mode = 0; mode < 3; mode++) {
        if (mode == 2) {
          gl_setup();
          CHECK(vs_main == 0 && vs_main_ad == 0 && vs_main_glass == 0 && vs_post == 0 && progs[MB_PROG_UI_AD].p == 0);
        }
        if (mode != 1) {
          // two glyphs: page 0 and page 1 of the words' atlas
          CHECK(gl_atlas_side_for(0) == side && gl_atlas_pages(0, 2) == 1 && gl_atlas_have[0] == 2);
          {
            unsigned char cover[16 * 16];
            memset(cover, 255, sizeof cover);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D_ARRAY, atlas);
            gl_atlas_sub(0, 0, 0, 16, 16, cover);
            memset(cover, 160, sizeof cover);
            gl_atlas_sub(0, 0, side, 16, 16, cover);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
          }
        }
        gl_batch_split_kinds = mode == 0;
        gl_liquid_plain_off = mode == 0;
        glass_forget();
        gl_adaptive_reset();
        canvas_lost();
        for (int f = 0; f < 6; f++) gl_present(ms, n, 0.98, 0.98, 0.99);
        instanced_draws = 0;
        glass_forget();
        gl_present(ms, n, 0.98, 0.98, 0.99);
        if (mode < 2) draws[mode] = instanced_draws;
        if (mode == 0) split = pixels_of_fb(test_fb);
        else if (mode == 1) grouped = pixels_of_fb(test_fb);
        else again = pixels_of_fb(test_fb);
        epoxy_glBindFramebuffer(GL_FRAMEBUFFER, test_fb);
      }
      gl_batch_split_kinds = 0;
      gl_liquid_plain_off = 0;
      int md = max_pixel_diff(split, grouped, px_bytes);
      CHECK(md == 0 && memcmp(split, grouped, px_bytes) == 0);
      CHECK(draws[1] < draws[0]);
      CHECK(vs_main_ad != 0 && progs[MB_PROG_UI_AD].p != 0 && memcmp(again, grouped, px_bytes) == 0);
      // (the programs made in the new context: the plain UI's and the adaptive ink's, glass's plain single liquid's (its
      // tint 0x67: never a droplet), not the droplet's; no shapes' bands)
      CHECK(progs[MB_PROG_UI].p && progs[MB_PROG_UI_AD].p && progs[MB_PROG_LIQUID_PLAIN].p && progs[MB_PROG_LIQUID_SINGLE].p == 0);
      // (what it draws: the glyph of page 1 at its own cover, the dark band's words and tint turned light, the blur
      // layer's edge soft)
      size_t row = (size_t)(fb_h - 1 - 2 * 138) * (size_t)fb_w * 4;
      CHECK(abs((int)grouped[row + 2 * 38 * 4] - 26) <= 3 && grouped[row + 2 * 58 * 4] > 60);
      size_t at_w = ((size_t)(fb_h - 1 - 2 * 90) * (size_t)fb_w + 2 * 18) * 4;
      CHECK(grouped[at_w] > 150);
      size_t edge = ((size_t)(fb_h - 1 - 2 * 260) * (size_t)fb_w + 2 * 30) * 4;
      CHECK(grouped[edge + 1] > 60 && grouped[edge + 1] < 230);
      if (failed)
        fprintf(stderr, "gles_render_test: mixed kinds draws split=%d grouped=%d md=%d g0=%d g1=%d w=%d edge=%d\n",
                draws[0], draws[1], md, grouped[row + 2 * 38 * 4], grouped[row + 2 * 58 * 4], grouped[at_w],
                grouped[edge + 1]);
      free(split);
      free(grouped);
      free(again);
      CHECK(gl_atlas_pages(0, 1) == 1);
      CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
      printf("gles_render: mixed_kinds_one_draw_a_group ok (draws %d -> %d)\n", draws[0], draws[1]);

      // (one capture's single liquids, one not clear and one clear with a pressed slider's droplet, in one run: drawn
      // the same to the byte with the droplet's program for all of them (gl_liquid_plain_off) and as the run's program
      // is chosen (glass_run_prog), never with the plain one that drops the droplet)
      {
        float lq[5 * MB_INST];
        int ln = 0;
        rect_at(lq + ln++ * MB_INST, 0, 0, 150, 300, 0, 0.98, 0.98, 0.99, 0, 150.0, 300.0);
        rect_at(lq + ln * MB_INST, 0, 10, 150, 70, 0, 0.9, 0.3, 0.1, 0, 150.0, 300.0);  // what the glass bends
        lq[ln * MB_INST + 4] = 0.0;
        ln++;
        rect_at(lq + ln++ * MB_INST, 60, 0, 12, 100, 0, 0.1, 0.2, 0.8, 0, 150.0, 300.0);
        int first = ln;
        rect_at(lq + ln * MB_INST, 10, 20, 60, 40, 6, 1.0, 1.0, 1.0, -71, 150.0, 300.0);  // not clear: 0.404
        lq[ln * MB_INST + 4] = 20.0; lq[ln * MB_INST + 6] = 1.0; lq[ln * MB_INST + 7] = 2.0;
        lq[ln * MB_INST + 11] = 0.404f; lq[ln * MB_INST + 13] = 10.0; lq[ln * MB_INST + 15] = 1.0;
        ln++;
        rect_at(lq + ln * MB_INST, 80, 20, 60, 40, 6, 1.0, 1.0, 1.0, -71, 150.0, 300.0);  // clear, a pressed slider's droplet
        lq[ln * MB_INST + 4] = 20.0; lq[ln * MB_INST + 6] = 1.0; lq[ln * MB_INST + 7] = -16.0;
        lq[ln * MB_INST + 11] = 0.0f; lq[ln * MB_INST + 12] = 1.0f; lq[ln * MB_INST + 13] = 10.0; lq[ln * MB_INST + 15] = 1.0;
        ln++;
        CHECK(prog_group_of(6, 0.0f, lq[first * MB_INST + 11]) == MB_PROG_LIQUID_PLAIN &&
              prog_group_of(6, 0.0f, lq[(first + 1) * MB_INST + 11]) == MB_PROG_LIQUID_SINGLE);
        CHECK(glass_run_prog(lq, first, first + 2) == MB_PROG_LIQUID_SINGLE && glass_run_prog(lq, first, first + 1) == MB_PROG_LIQUID_PLAIN &&
              glass_run_prog(lq, first + 1, first + 2) == MB_PROG_LIQUID_SINGLE);
        unsigned char *px2[2] = {NULL, NULL};
        for (int mode = 0; mode < 2; mode++) {
          gl_liquid_plain_off = mode == 0;
          glass_forget();
          gl_adaptive_reset();
          canvas_lost();
          for (int f = 0; f < 3; f++) gl_present(lq, ln, 0.98, 0.98, 0.99);
          px2[mode] = pixels_of_fb(test_fb);
          epoxy_glBindFramebuffer(GL_FRAMEBUFFER, test_fb);
        }
        gl_liquid_plain_off = 0;
        int lmd = max_pixel_diff(px2[0], px2[1], px_bytes);
        CHECK(lmd == 0 && memcmp(px2[0], px2[1], px_bytes) == 0);
        if (failed) fprintf(stderr, "gles_render_test: one capture's plain and clear liquids md=%d\n", lmd);
        free(px2[0]);
        free(px2[1]);
        CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
        printf("gles_render: liquid_run_one_program ok\n");
      }

      // use_prog elides redundant glUseProgram calls when the active program is unchanged
      // (both on cache-hit fast return and when prog_gen advances for uniform updates).
      use_prog(MB_PROG_UI);
      int up0 = use_program_calls;
      use_prog(MB_PROG_UI);
      use_prog(MB_PROG_UI);
      CHECK(use_program_calls == up0 && prog_cur == &progs[MB_PROG_UI]);
      prog_gen++;
      use_prog(MB_PROG_UI);
      CHECK(use_program_calls == up0 && progs[MB_PROG_UI].gen == prog_gen && prog_cur == &progs[MB_PROG_UI]);
      use_prog(MB_PROG_UI_AD);
      use_prog(MB_PROG_UI);
      CHECK(use_program_calls == up0 + 2 && prog_cur == &progs[MB_PROG_UI]);
      printf("gles_render: use_prog_elision ok\n");

      // Dark-glass adaptive ink contrast boost + local bright-patch scan + overlapping ad_cur_mask disambiguation
      {
        int f0 = failed;
        float dsc[4 * MB_INST];
        size_t px_center = ((size_t)(fb_h - 1 - 2 * 120) * (size_t)fb_w + 2 * 75) * 4;
        // Case 1: white backdrop + dark adaptive glass (5,100,140,40) + 0.68 gray icon stroke (kind=10) -> lifted >= 235
        rect_at(dsc + 0 * MB_INST, 0, 0, 150, 300, 0, 1.0, 1.0, 1.0, 0, 150.0, 300.0);
        rect_at(dsc + 1 * MB_INST, 5, 100, 140, 40, 6, 0.05, 0.05, 0.06, -80, 150.0, 300.0);
        dsc[1 * MB_INST + 4] = 20.0; dsc[1 * MB_INST + 6] = 1.0; dsc[1 * MB_INST + 7] = 2.0;
        dsc[1 * MB_INST + 11] = 0.32; dsc[1 * MB_INST + 14] = -1.0; dsc[1 * MB_INST + 15] = 1.0;
        dsc[1 * MB_INST + 21] = 4.0;
        rect_at(dsc + 2 * MB_INST, 67, 112, 16, 16, 10, 0.68, 0.68, 0.68, 0, 150.0, 300.0);
        dsc[2 * MB_INST + 4] = 4.0;
        dsc[2 * MB_INST + 12] = 0.1; dsc[2 * MB_INST + 13] = 0.5;
        dsc[2 * MB_INST + 14] = 0.9; dsc[2 * MB_INST + 15] = 0.5;
        dsc[2 * MB_INST + 21] = 75.0; dsc[2 * MB_INST + 22] = 120.0; dsc[2 * MB_INST + 23] = 40.0;
        glass_forget(); gl_adaptive_reset(); canvas_lost();
        for (int k = 0; k < 4; k++) gl_present(dsc, 3, 1.0, 1.0, 1.0);
        unsigned char *p1 = pixels_of_fb(test_fb);
        int bright_dk = p1[px_center];
        free(p1);
        CHECK(bright_dk >= 235);

        // Case 2: dark backdrop (0.01) + same dark adaptive glass -> stays near 0.68 (~173)
        dsc[0 * MB_INST + 8] = dsc[0 * MB_INST + 9] = dsc[0 * MB_INST + 10] = 0.01;
        glass_forget(); gl_adaptive_reset(); canvas_lost();
        for (int k = 0; k < 4; k++) gl_present(dsc, 3, 0.01, 0.01, 0.01);
        unsigned char *p2 = pixels_of_fb(test_fb);
        int dark_dk = p2[px_center];
        free(p2);
        CHECK(dark_dk >= 150 && dark_dk <= 195 && dark_dk < bright_dk - 40);

        // Case 3: white backdrop + light adaptive glass -> stays near 0.68 (~173)
        dsc[0 * MB_INST + 8] = dsc[0 * MB_INST + 9] = dsc[0 * MB_INST + 10] = 1.0;
        dsc[1 * MB_INST + 8] = dsc[1 * MB_INST + 9] = dsc[1 * MB_INST + 10] = 1.0;
        dsc[1 * MB_INST + 11] = 0.404;
        glass_forget(); gl_adaptive_reset(); canvas_lost();
        for (int k = 0; k < 4; k++) gl_present(dsc, 3, 1.0, 1.0, 1.0);
        unsigned char *p3 = pixels_of_fb(test_fb);
        int bright_lt = p3[px_center];
        free(p3);
        CHECK(bright_lt >= 150 && bright_lt <= 195);

        // Case 4: dark backdrop (0.01) + small 10x10 white patch at (70,115) under dark adaptive glass -> local scan lifts >= 235
        rect_at(dsc + 0 * MB_INST, 0, 0, 150, 300, 0, 0.01, 0.01, 0.01, 0, 150.0, 300.0);
        rect_at(dsc + 1 * MB_INST, 70, 115, 10, 10, 0, 1.0, 1.0, 1.0, 0, 150.0, 300.0);
        rect_at(dsc + 2 * MB_INST, 5, 100, 140, 40, 6, 0.05, 0.05, 0.06, -81, 150.0, 300.0);
        dsc[2 * MB_INST + 4] = 20.0; dsc[2 * MB_INST + 6] = 1.0; dsc[2 * MB_INST + 7] = 2.0;
        dsc[2 * MB_INST + 11] = 0.32; dsc[2 * MB_INST + 14] = -1.0; dsc[2 * MB_INST + 15] = 1.0;
        dsc[2 * MB_INST + 21] = 4.0;
        rect_at(dsc + 3 * MB_INST, 67, 112, 16, 16, 10, 0.68, 0.68, 0.68, 0, 150.0, 300.0);
        dsc[3 * MB_INST + 4] = 4.0;
        dsc[3 * MB_INST + 12] = 0.1; dsc[3 * MB_INST + 13] = 0.5;
        dsc[3 * MB_INST + 14] = 0.9; dsc[3 * MB_INST + 15] = 0.5;
        dsc[3 * MB_INST + 21] = 75.0; dsc[3 * MB_INST + 22] = 120.0; dsc[3 * MB_INST + 23] = 40.0;
        glass_forget(); gl_adaptive_reset(); canvas_lost();
        for (int k = 0; k < 4; k++) gl_present(dsc, 4, 0.01, 0.01, 0.01);
        unsigned char *p4 = pixels_of_fb(test_fb);
        int patch_dk = p4[px_center];
        free(p4);
        CHECK(patch_dk >= 235);

        // Case 4b: off-grid 10x10 white patch at (35,115) (between 3x5 grid columns 21.8 and 48.4) -> AD_FS <=8pt sweep lifts >= 235
        rect_at(dsc + 1 * MB_INST, 35, 115, 10, 10, 0, 1.0, 1.0, 1.0, 0, 150.0, 300.0);
        glass_forget(); gl_adaptive_reset(); canvas_lost();
        for (int k = 0; k < 4; k++) gl_present(dsc, 4, 0.01, 0.01, 0.01);
        unsigned char *p4b = pixels_of_fb(test_fb);
        int patch_off_dk = p4b[px_center];
        free(p4b);
        CHECK(patch_off_dk >= 235);

        // Case 4c: wide dark capsule (340x48, hx=170 >= 150) with 10x10 white patch at worst horizontal phase
        // (midway between coarse 21-col samples) swept across 5 vertical scroll positions -> every frame lifts >= 235 (zero flicker)
        int patch_wide_min = 255;
        {
          GLuint wtex = 0, wfb = 0;
          int prev_fb_w = fb_w, prev_fb_h = fb_h;
          double prev_cw = cur_w, prev_ch = cur_h, prev_sc = cur_scale;
          GLuint prev_tfb = target_fb;
          fb_w = 400; fb_h = 200; cur_w = 400.0; cur_h = 200.0; cur_scale = 1.0;
          glGenTextures(1, &wtex);
          glBindTexture(GL_TEXTURE_2D, wtex);
          glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
          glGenFramebuffers(1, &wfb);
          epoxy_glBindFramebuffer(GL_FRAMEBUFFER, wfb);
          glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, wtex, 0);
          CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
          target_fb = wfb; current_draw_fb = wfb;
          float wsc[4 * MB_INST];
          rect_at(wsc + 0 * MB_INST, 0, 0, 400, 200, 0, 0.01, 0.01, 0.01, 0, 400.0, 200.0);
          rect_at(wsc + 2 * MB_INST, 30, 76, 340, 48, 6, 0.05, 0.05, 0.06, -86, 400.0, 200.0);
          wsc[2 * MB_INST + 4] = 24.0; wsc[2 * MB_INST + 6] = 1.0; wsc[2 * MB_INST + 7] = 2.0;
          wsc[2 * MB_INST + 11] = 0.32; wsc[2 * MB_INST + 14] = -1.0; wsc[2 * MB_INST + 15] = 1.0;
          wsc[2 * MB_INST + 21] = 4.0;
          rect_at(wsc + 3 * MB_INST, 192, 92, 16, 16, 10, 0.68, 0.68, 0.68, 0, 400.0, 200.0);
          wsc[3 * MB_INST + 4] = 4.0;
          wsc[3 * MB_INST + 12] = 0.1; wsc[3 * MB_INST + 13] = 0.5;
          wsc[3 * MB_INST + 14] = 0.9; wsc[3 * MB_INST + 15] = 0.5;
          wsc[3 * MB_INST + 21] = 200.0; wsc[3 * MB_INST + 22] = 100.0; wsc[3 * MB_INST + 23] = 48.0;
          const double scroll_ys[5] = {78.0, 86.0, 94.0, 102.0, 110.0};
          size_t wcenter = ((size_t)(fb_h - 1 - 100) * (size_t)fb_w + (size_t)200) * 4;
          for (int si = 0; si < 5; si++) {
            rect_at(wsc + 1 * MB_INST, 233.0, scroll_ys[si], 10.0, 10.0, 0, 1.0, 1.0, 1.0, 0, 400.0, 200.0);
            glass_forget(); gl_adaptive_reset(); canvas_lost();
            for (int k = 0; k < 2; k++) gl_present(wsc, 4, 0.01, 0.01, 0.01);
            unsigned char *pw = pixels_of_fb(wfb);
            if ((int)pw[wcenter] < patch_wide_min) patch_wide_min = (int)pw[wcenter];
            free(pw);
          }
          CHECK(patch_wide_min >= 235);
          glass_forget(); gl_adaptive_reset(); canvas_lost();
          glDeleteFramebuffers(1, &wfb);
          glDeleteTextures(1, &wtex);
          fb_w = prev_fb_w; fb_h = prev_fb_h; cur_w = prev_cw; cur_h = prev_ch; cur_scale = prev_sc;
          target_fb = prev_tfb; current_draw_fb = prev_tfb;
          epoxy_glBindFramebuffer(GL_FRAMEBUFFER, test_fb);
        }

        // Case 5: overlapping same-center dark capsule (tid=-82) then light capsule (tid=-83) over white backdrop -> ad_cur_mask beats prefer_dark
        rect_at(dsc + 0 * MB_INST, 0, 0, 150, 300, 0, 1.0, 1.0, 1.0, 0, 150.0, 300.0);
        rect_at(dsc + 1 * MB_INST, 5, 100, 140, 40, 6, 0.05, 0.05, 0.06, -82, 150.0, 300.0);
        dsc[1 * MB_INST + 4] = 20.0; dsc[1 * MB_INST + 6] = 1.0; dsc[1 * MB_INST + 7] = 2.0;
        dsc[1 * MB_INST + 11] = 0.32; dsc[1 * MB_INST + 14] = -1.0; dsc[1 * MB_INST + 15] = 1.0;
        dsc[1 * MB_INST + 21] = 4.0;
        rect_at(dsc + 2 * MB_INST, 45, 100, 60, 40, 6, 1.0, 1.0, 1.0, -83, 150.0, 300.0);
        dsc[2 * MB_INST + 4] = 20.0; dsc[2 * MB_INST + 6] = 1.0; dsc[2 * MB_INST + 7] = 2.0;
        dsc[2 * MB_INST + 11] = 0.404; dsc[2 * MB_INST + 14] = -1.0; dsc[2 * MB_INST + 15] = 1.0;
        dsc[2 * MB_INST + 21] = 4.0;
        rect_at(dsc + 3 * MB_INST, 67, 112, 16, 16, 10, 0.68, 0.68, 0.68, 0, 150.0, 300.0);
        dsc[3 * MB_INST + 4] = 4.0;
        dsc[3 * MB_INST + 12] = 0.1; dsc[3 * MB_INST + 13] = 0.5;
        dsc[3 * MB_INST + 14] = 0.9; dsc[3 * MB_INST + 15] = 0.5;
        dsc[3 * MB_INST + 21] = 75.0; dsc[3 * MB_INST + 22] = 120.0; dsc[3 * MB_INST + 23] = 40.0;
        glass_forget(); gl_adaptive_reset(); canvas_lost();
        for (int k = 0; k < 4; k++) gl_present(dsc, 4, 1.0, 1.0, 1.0);
        unsigned char *p5 = pixels_of_fb(test_fb);
        int overlap_lt = p5[px_center];
        free(p5);
        CHECK(overlap_lt >= 150 && overlap_lt <= 195);
        // Also verify read-only snapshot path (draw_kept_read: ad_mode == 0) preserves ad_cur_mask
        draw_kept_read();
        unsigned char *p5r = pixels_of_fb(read_fb);
        int overlap_lt_rd = p5r[px_center];
        free(p5r);
        epoxy_glBindFramebuffer(GL_FRAMEBUFFER, test_fb);
        current_draw_fb = test_fb;
        CHECK(overlap_lt_rd >= 150 && overlap_lt_rd <= 195);
        CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
        if (failed == f0) {
          printf("gles_render: dark_glass_adaptive_ink_and_cur_mask ok (bright_dk=%d dark_dk=%d bright_lt=%d patch_dk=%d patch_off=%d patch_wide_min=%d overlap_lt=%d/%d)\n",
                 bright_dk, dark_dk, bright_lt, patch_dk, patch_off_dk, patch_wide_min, overlap_lt, overlap_lt_rd);
        }

        // Scroll hot-path invariants:
        // 1) Steady glass re-blurs during scroll issue 0 glGetError driver flushes and 0 per-blur glCheckFramebufferStatus
        //    (at most 1 pre-pass check per frame on external/default FBOs, and 0 on canvas_fb partial redraws).
        // 2) Updating ad_cur_mask without bumping prog_gen sends only u_ad_cur (0 glUniform4fv re-uploads).
        {
          int sf0 = failed;
          float ssc[6 * MB_INST];
          rect_at(ssc + 0 * MB_INST, 0, 0, 150, 300, 0, 0.1, 0.1, 0.1, 0, 150.0, 300.0);
          rect_at(ssc + 1 * MB_INST, 10, 40, 40, 140, 0, 0.9, 0.4, 0.2, 0, 150.0, 300.0);
          rect_at(ssc + 2 * MB_INST, 5, 40, 140, 40, 6, 0.05, 0.05, 0.06, -84, 150.0, 300.0);
          ssc[2 * MB_INST + 4] = 20.0; ssc[2 * MB_INST + 6] = 1.0; ssc[2 * MB_INST + 7] = 2.0;
          ssc[2 * MB_INST + 11] = 0.32; ssc[2 * MB_INST + 14] = -1.0; ssc[2 * MB_INST + 15] = 1.0;
          ssc[2 * MB_INST + 21] = 4.0;
          rect_at(ssc + 3 * MB_INST, 5, 140, 140, 40, 6, 0.05, 0.05, 0.06, -85, 150.0, 300.0);
          ssc[3 * MB_INST + 4] = 20.0; ssc[3 * MB_INST + 6] = 1.0; ssc[3 * MB_INST + 7] = 2.0;
          ssc[3 * MB_INST + 11] = 0.32; ssc[3 * MB_INST + 14] = -1.0; ssc[3 * MB_INST + 15] = 1.0;
          ssc[3 * MB_INST + 21] = 4.0;
          rect_at(ssc + 4 * MB_INST, 67, 52, 16, 16, 10, 0.68, 0.68, 0.68, 0, 150.0, 300.0);
          ssc[4 * MB_INST + 4] = 4.0;
          ssc[4 * MB_INST + 12] = 0.1; ssc[4 * MB_INST + 13] = 0.5;
          ssc[4 * MB_INST + 14] = 0.9; ssc[4 * MB_INST + 15] = 0.5;
          ssc[4 * MB_INST + 21] = 75.0; ssc[4 * MB_INST + 22] = 60.0; ssc[4 * MB_INST + 23] = 40.0;
          rect_at(ssc + 5 * MB_INST, 67, 152, 16, 16, 10, 0.68, 0.68, 0.68, 0, 150.0, 300.0);
          ssc[5 * MB_INST + 4] = 4.0;
          ssc[5 * MB_INST + 12] = 0.1; ssc[5 * MB_INST + 13] = 0.5;
          ssc[5 * MB_INST + 14] = 0.9; ssc[5 * MB_INST + 15] = 0.5;
          ssc[5 * MB_INST + 21] = 75.0; ssc[5 * MB_INST + 22] = 160.0; ssc[5 * MB_INST + 23] = 40.0;
          // Cold pyramid and two slots, then two more pairs of slots before the LRU starts reusing them.
          mb_render_trim();
          int rgb0 = sim_rgb10a2_2d_calls, rgba0 = sim_rgba8_2d_calls, tl0 = tex_level_checks;
          int cold_fb = fb_status_checks, cold_err = gl_error_checks;
          gl_dirty_add(0, 0, 150, 300);
          gl_present(ssc, 6, 0.1, 0.1, 0.1);
          for (int k = 1; k <= 2; k++) {
            ssc[MB_INST] = 10.0 + k * 2.0;
            gl_present(ssc, 6, 0.1, 0.1, 0.1);
          }
          printf("gles scroll cold: rgb10=%d rgba8=%d fb=%d err=%d\n", sim_rgb10a2_2d_calls - rgb0,
                 sim_rgba8_2d_calls - rgba0, fb_status_checks - cold_fb, gl_error_checks - cold_err);
          CHECK(sim_rgb10a2_2d_calls - rgb0 == 10 && sim_rgba8_2d_calls - rgba0 == 4);
          CHECK(fb_status_checks - cold_fb == 3 + 5 + 6 && gl_error_checks == cold_err);
          int alloc0 = sim_rgb10a2_2d_calls + sim_rgba8_2d_calls;
          // 1a) Full-frame scroll on external FBO: 2 glasses x 4 frames = 8 blurs, <= 4 pre-pass fb checks, 0 glGetError
          int bl0 = blurs_made, fb0 = fb_status_checks, err0 = gl_error_checks;
          for (int k = 1; k <= 4; k++) {
            ssc[1 * MB_INST + 0] = 10.0 + k * 8.0;
            gl_present(ssc, 6, 0.1, 0.1, 0.1);
          }
          int d_bl = blurs_made - bl0;
          int d_fb = fb_status_checks - fb0;
          int d_err = gl_error_checks - err0;
          CHECK(d_bl >= 8 && d_fb <= 4 && d_err == 0);
          CHECK(sim_rgb10a2_2d_calls + sim_rgba8_2d_calls == alloc0);
          cold_fb = fb_status_checks;
          rgba0 = sim_rgba8_2d_calls;
          // 1b) Partial-redraw scroll on canvas_fb (<65% viewport area): 2 glasses x 4 frames = 8 blurs, 0 fb checks, 0 glGetError
          gl_dirty_add(0, 35, 150, 150);
          gl_present(ssc, 6, 0.1, 0.1, 0.1);
          printf("gles scroll canvas creation: rgba8=%d fb=%d err=%d\n", sim_rgba8_2d_calls - rgba0,
                 fb_status_checks - cold_fb, gl_error_checks - cold_err);
          CHECK(sim_rgba8_2d_calls - rgba0 == 1 && fb_status_checks - cold_fb == 1 && gl_error_checks == cold_err);
          int cbl0 = blurs_made, cfb0 = fb_status_checks, cerr0 = gl_error_checks;
          for (int k = 5; k <= 8; k++) {
            ssc[1 * MB_INST + 0] = 10.0 + k * 8.0;
            gl_dirty_add(0, 35, 150, 150);
            gl_present(ssc, 6, 0.1, 0.1, 0.1);
          }
          int cd_bl = blurs_made - cbl0;
          int cd_fb = fb_status_checks - cfb0;
          int cd_err = gl_error_checks - cerr0;
          CHECK(cd_bl >= 8 && cd_fb == 0 && cd_err == 0);
          CHECK(sim_rgb10a2_2d_calls + sim_rgba8_2d_calls == alloc0 + 1 && tex_level_checks == tl0);
          printf("gles scroll hot: full=%d/%d/%d canvas=%d/%d/%d (blurs/fb/err) tex_level=%d\n",
                 d_bl, d_fb, d_err, cd_bl, cd_fb, cd_err, tex_level_checks - tl0);

          // 2) Targeted u_ad_cur update: changing ad_cur_mask alone must not trigger glUniform4fv
          use_prog(MB_PROG_UI_AD);
          int u4_0 = uniform4fv_calls;
          uint32_t saved_mask = ad_cur_mask;
          ad_cur_mask = saved_mask ^ 3u;
          use_prog(MB_PROG_UI_AD);
          int u4_delta = uniform4fv_calls - u4_0;
          CHECK(u4_delta == 0 && progs[MB_PROG_UI_AD].ad_cur_sent == ad_cur_mask);
          ad_cur_mask = saved_mask;
          use_prog(MB_PROG_UI_AD);
          CHECK(feedback_loops == 0 && epoxy_glGetError() == GL_NO_ERROR);
          if (failed == sf0) {
            printf("gles_render: scroll_blur_zero_flushes_and_ad_cur_elision ok (full: blurs=%d fb=%d err=%d; canvas: blurs=%d fb=%d err=%d; u4fv=%d)\n",
                   d_bl, d_fb, d_err, cd_bl, cd_fb, cd_err, u4_delta);
          }
        }
      }

      // Surface layers: kind == 16 linear gradient (endpoints, midpoint, rounded clip, fractional-edge grow=1.0 AA
      // fringe) and kind == 2 inset shadow (c2.x < -0.5: sharp top highlight with zero side leak & soft inset shadow).
      {
        int f0 = failed;
        float sl[MB_INST];
        // 1a. kind == 16 vertical red->blue gradient at (20, 20.30, 80, 40) @ 2x
        rect_at(sl, 20.0, 20.30, 80.0, 40.0, 16, 1.0, 0.0, 0.0, 0, 150.0, 300.0);
        sl[12] = 0.0; sl[13] = 0.0; sl[14] = 1.0; sl[15] = 1.0;
        sl[21] = 0.0; sl[22] = 1.0;
        glass_forget(); gl_adaptive_reset(); canvas_lost();
        gl_present(sl, 1, 0.0, 0.0, 0.0);
        unsigned char *pg = pixels_of_fb(test_fb);
        size_t o_fringe = ((size_t)(fb_h - 1 - 40) * (size_t)fb_w + 120) * 4;
        size_t o_top = ((size_t)(fb_h - 1 - 44) * (size_t)fb_w + 120) * 4;
        size_t o_mid = ((size_t)(fb_h - 1 - 81) * (size_t)fb_w + 120) * 4;
        size_t o_bot = ((size_t)(fb_h - 1 - 118) * (size_t)fb_w + 120) * 4;
        int g_fringe = pg[o_fringe];
        int g_top_r = pg[o_top], g_top_b = pg[o_top + 2];
        int g_mid_r = pg[o_mid], g_mid_b = pg[o_mid + 2];
        int g_bot_r = pg[o_bot], g_bot_b = pg[o_bot + 2];
        free(pg);
        CHECK(g_fringe >= 85 && g_fringe <= 125);
        CHECK(g_top_r >= 230 && g_top_b <= 25);
        CHECK(g_mid_r >= 115 && g_mid_r <= 140 && g_mid_b >= 115 && g_mid_b <= 140);
        CHECK(g_bot_b >= 230 && g_bot_r <= 25);

        // 1b. kind == 16 rounded rect (r=12): outer corner stays black
        rect_at(sl, 20.0, 20.0, 80.0, 40.0, 16, 1.0, 0.0, 0.0, 0, 150.0, 300.0);
        sl[4] = 12.0; sl[36] = sl[37] = sl[38] = sl[39] = 12.0;
        sl[12] = 0.0; sl[13] = 0.0; sl[14] = 1.0; sl[15] = 1.0;
        sl[21] = 0.0; sl[22] = 1.0;
        glass_forget(); canvas_lost();
        gl_present(sl, 1, 0.0, 0.0, 0.0);
        unsigned char *pr = pixels_of_fb(test_fb);
        int g_corner = pr[((size_t)(fb_h - 1 - 42) * (size_t)fb_w + 42) * 4];
        free(pr);
        CHECK(g_corner == 0);

        // 2a. kind == 2 sharp inset top highlight (c2=(-1, 0, 1.0, 0), blur=0)
        rect_at(sl, 20.0, 20.0, 80.0, 40.0, 2, 1.0, 1.0, 1.0, 0, 150.0, 300.0);
        sl[4] = 8.0; sl[36] = sl[37] = sl[38] = sl[39] = 8.0;
        sl[12] = -1.0; sl[13] = 0.0; sl[14] = 1.0; sl[15] = 0.0;
        glass_forget(); canvas_lost();
        gl_present(sl, 1, 0.0, 0.0, 0.0);
        unsigned char *ps = pixels_of_fb(test_fb);
        int in_sharp_top = ps[((size_t)(fb_h - 1 - 40) * (size_t)fb_w + 120) * 4];
        int in_sharp_side = ps[((size_t)(fb_h - 1 - 80) * (size_t)fb_w + 40) * 4];
        int in_sharp_mid = ps[((size_t)(fb_h - 1 - 80) * (size_t)fb_w + 120) * 4];
        free(ps);
        CHECK(in_sharp_top >= 230 && in_sharp_side <= 2 && in_sharp_mid == 0);

        // 2b. kind == 2 soft inset shadow (c2=(-1, 0, 4.0, 0), sigma=2.0)
        rect_at(sl, 20.0, 20.0, 80.0, 40.0, 2, 1.0, 1.0, 1.0, 0, 150.0, 300.0);
        sl[4] = 8.0; sl[7] = 2.0; sl[36] = sl[37] = sl[38] = sl[39] = 8.0;
        sl[12] = -1.0; sl[13] = 0.0; sl[14] = 4.0; sl[15] = 0.0;
        glass_forget(); canvas_lost();
        gl_present(sl, 1, 0.0, 0.0, 0.0);
        unsigned char *pf = pixels_of_fb(test_fb);
        int in_soft_top = pf[((size_t)(fb_h - 1 - 44) * (size_t)fb_w + 120) * 4];
        int in_soft_out = pf[((size_t)(fb_h - 1 - 36) * (size_t)fb_w + 120) * 4];
        free(pf);
        CHECK(in_soft_top >= 100 && in_soft_out == 0);
        CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
        if (failed == f0) {
          printf("gles_render: surface_layers_gradient_and_inset_shadow ok (fringe=%d top=%d mid=%d/%d bot=%d sharp=%d/%d/%d soft=%d/%d)\n",
                 g_fringe, g_top_r, g_mid_r, g_mid_b, g_bot_b, in_sharp_top, in_sharp_side, in_sharp_mid, in_soft_top, in_soft_out);
        }
      }

      // kind == 17 hardware perspective-correct textured quad over MB_LAYER_TEX 2x2 checkerboard
      // (verifies flip_layer_uvs for kind==17, v_ramp reuse within 15 varyings, projective midpoint x=82pt, r=12 clip).
      {
        int f0 = failed;
        const int LID = 2097152;
        float checker[4 * MB_INST];
        rect_at(checker + 0 * MB_INST, 0.0, 0.0, 40.0, 30.0, 0, 1.0, 0.0, 0.0, 0, 160.0, 120.0);
        rect_at(checker + 1 * MB_INST, 40.0, 0.0, 40.0, 30.0, 0, 0.0, 1.0, 0.0, 0, 160.0, 120.0);
        rect_at(checker + 2 * MB_INST, 0.0, 30.0, 40.0, 30.0, 0, 0.0, 0.0, 1.0, 0, 160.0, 120.0);
        rect_at(checker + 3 * MB_INST, 40.0, 30.0, 40.0, 30.0, 0, 1.0, 1.0, 0.0, 0, 160.0, 120.0);
        glass_forget(); canvas_lost();
        CHECK(gl_layer_render(LID, 160, 120, 2.0, checker, 4) == 1);

        float pq[MB_INST];
        memset(pq, 0, sizeof pq);
        pq[0] = 40.0; pq[1] = 10.0; pq[2] = 80.0; pq[3] = 100.0;
        pq[4] = 12.0; pq[5] = 17.0; pq[6] = 80.0; pq[7] = 60.0;
        pq[8] = 1.0; pq[9] = 1.0; pq[10] = 1.0; pq[11] = 1.0;
        pq[12] = 0.0; pq[13] = 0.0; pq[14] = 1.0; pq[15] = 1.0;
        pq[16] = 0.0; pq[17] = 0.0; pq[18] = 300.0; pq[19] = 300.0;
        pq[20] = (double)(MB_LAYER_TEX + LID);
        pq[32] = 40.0; pq[33] = 10.0; pq[34] = 120.0; pq[35] = 30.0;
        pq[36] = 40.0; pq[37] = 110.0; pq[38] = 120.0; pq[39] = 90.0;
        pq[52] = 0.75; pq[53] = 1.25; pq[54] = 0.75; pq[55] = 1.25;

        gl_present(pq, 1, 0.0, 0.0, 0.0);
        unsigned char *pp = pixels_of_fb(test_fb);
        gl_layer_destroy(LID);

        const unsigned char *p_tl82 = pp + ((size_t)(fb_h - 1 - 90) * (size_t)fb_w + 164) * 4u;
        const unsigned char *p_bl82 = pp + ((size_t)(fb_h - 1 - 150) * (size_t)fb_w + 164) * 4u;
        const unsigned char *p_tr98 = pp + ((size_t)(fb_h - 1 - 90) * (size_t)fb_w + 196) * 4u;
        const unsigned char *p_br98 = pp + ((size_t)(fb_h - 1 - 150) * (size_t)fb_w + 196) * 4u;
        const unsigned char *p_corner = pp + ((size_t)(fb_h - 1 - 24) * (size_t)fb_w + 82) * 4u;
        const unsigned char *p_fore_l = pp + ((size_t)(fb_h - 1 - 44) * (size_t)fb_w + 90) * 4u;
        const unsigned char *p_fore_r = pp + ((size_t)(fb_h - 1 - 44) * (size_t)fb_w + 230) * 4u;
        CHECK(p_tl82[0] > 220 && p_tl82[1] < 30 && p_tl82[2] < 30);
        CHECK(p_bl82[2] > 220 && p_bl82[0] < 30 && p_bl82[1] < 30);
        CHECK(p_tr98[1] > 220 && p_tr98[0] < 30 && p_tr98[2] < 30);
        CHECK(p_br98[0] > 220 && p_br98[1] > 220 && p_br98[2] < 30);
        CHECK(p_corner[0] == 0 && p_corner[1] == 0 && p_corner[2] == 0);
        CHECK(p_fore_l[0] > 220 && p_fore_r[0] == 0 && p_fore_r[1] == 0 && p_fore_r[2] == 0);
        int tl82_r = p_tl82[0], bl82_b = p_bl82[2], tr98_g = p_tr98[1], br98_r = p_br98[0], c0 = p_corner[0];
        free(pp);
        CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
        if (failed == f0) {
          printf("gles_render: perspective_quad_3d_kind17 ok (tl82R=%d bl82B=%d tr98G=%d br98R=%d corner=%d)\n",
                 tl82_r, bl82_b, tr98_g, br98_r, c0);
        }
      }

      // Direct writes carry no summary. Compare their conservative scans with
      // expansion at presentation, including two disjoint parts of a blur layer.
      {
        int saved_parts = gl_parts_whole;
        gl_parts_whole = 0;
        float sc[5 * MB_INST];
        for (int scene = 0; scene < 3; scene++) {
          rect_at(sc, 10, 10, 40, 40, 0, 0.1, 0.4, 0.2, 0, 150, 300);
          int n = 1;
          uint32_t want = 0;
          if (scene == 1) {
            liquid_at(sc + MB_INST, 20, 40, 110, 50, 25, -1, 150, 300, 0);
            float *words = sc + 2 * MB_INST;
            rect_at(words, 40, 92, 40, 12, 7, 0.1, 0.1, 0.1, 0, 150, 300);
            words[6] = 7;
            words[21] = 60;
            words[22] = 98;
            words[23] = -3;
            n = 3;
            want = MB_SCAN_GLASS | MB_SCAN_AD | MB_SCAN_VEIL;
          } else if (scene == 2) {
            layer_scene(sc, 150, 300);
            n = 5;
            want = MB_SCAN_BLUR_LAYER;
          }
          unsigned char *px[2];
          for (int raw = 0; raw < 2; raw++) {
            gl_adaptive_reset();
            glass_forget();
            canvas_invalidate();
            for (int step = 0; step < (scene == 2 ? 2 : 1); step++) {
              if (scene == 2) sc[MB_INST + 8] = (float)step;
              gl_dirty_add(5, 5, 50, 50);
              gl_dirty_add(65, 10, 30, 40);
              int synced = rects_synced;
              if (raw) {
                int count = mb_groups_floats(fbuf, sc, n);
                gl_present_surface(count, 0, 0, 0, NULL, NULL);
              } else {
                gl_present(sc, n, 0, 0, 0);
              }
              CHECK(kept_scan_flags == (raw ? ~0u : want));
              CHECK(active_scan_flags == ~0u);
              if (step) CHECK(canvas_ok && rects_synced == synced);
            }
            px[raw] = pixels_of_fb(test_fb);
          }
          CHECK(memcmp(px[0], px[1], px_bytes) == 0);
          free(px[0]);
          free(px[1]);
        }
        gl_parts_whole = saved_parts;
        gl_adaptive_reset();
        canvas_invalidate();
        if (!failed) puts("gles_render: frame scan parity ok");
      }
      // A layer's picture drawn by the drawing thread of two (frame_mail.h fm_keep, as Android's frames are), the right
      // way up as gl_present draws it on one: a layer red over green shown, its frame drawn again (draw_kept) unturned,
      // and a layer drawn of a frame showing the first (a picture of a picture) shown the same way.
      {
        int f0 = failed;
        const int L1 = 2097160, L2 = 2097161;
        float tb[2 * MB_INST];
        rect_at(tb, 0.0, 0.0, 80.0, 30.0, 0, 1.0, 0.0, 0.0, 0, 80.0, 60.0);
        rect_at(tb + MB_INST, 0.0, 30.0, 80.0, 30.0, 0, 0.0, 1.0, 0.0, 0, 80.0, 60.0);
        glass_forget(); canvas_lost();
        CHECK(gl_layer_render(L1, 160, 120, 2.0, tb, 2) == 1);
        float q1[MB_INST], q2[MB_INST];
        rect_at(q1, 0.0, 0.0, 80.0, 60.0, 4, 1.0, 1.0, 1.0, (double)(MB_LAYER_TEX + L1), 150.0, 300.0);
        q1[12] = 0.0; q1[13] = 0.0; q1[14] = 1.0; q1[15] = 1.0;
        memcpy(q2, q1, sizeof q2);
        q2[20] = (float)(MB_LAYER_TEX + L2);
        gl_present(q1, 1, 0, 0, 0);
        unsigned char *upright = pixels_of_fb(test_fb);
        int tops[3], foots[3], k = 0;
        for (int pass = 0; pass < 2; pass++) {
          if (pass == 1) CHECK(gl_layer_render(L2, 160, 120, 2.0, q1, 1) == 1);
          handed_frame got;
          float *f = fm_present(gl_frame_floats(1), 1, 0.0, 0.0, 0.0, 150.0, 300.0, 2.0);
          CHECK(fm_made.scan_flags == ~0u);
          fm_made.count = mb_groups_floats_scan(f, pass == 0 ? q1 : q2, 1, 1, &fm_made.scan_flags);
          CHECK(fm_publish());
          CHECK(fm_take(&got));
          fm_keep(&got, 1);
          CHECK(kept_scan_flags == MB_SCAN_POS_TEX);
          gl_present_kept(kept_count, 0.0, 0.0, 0.0);
          for (int again = 0; again < (pass == 0 ? 2 : 1); again++) {
            if (again) draw_kept();
            unsigned char *pk = pixels_of_fb(test_fb);
            CHECK(memcmp(upright, pk, px_bytes) == 0);
            const unsigned char *top = pk + ((size_t)(fb_h - 1 - 20) * (size_t)fb_w + 80) * 4u;
            const unsigned char *foot = pk + ((size_t)(fb_h - 1 - 100) * (size_t)fb_w + 80) * 4u;
            CHECK(top[0] > 220 && top[1] < 30 && foot[1] > 220 && foot[0] < 30);
            tops[k] = top[0];
            foots[k] = foot[1];
            k++;
            free(pk);
          }
        }
        free(upright);
        // Disjoint strips can be drawn grouped by texture or alternating with
        // ordinary and rounded rectangles. Only the latter revisits bindings.
        float strips[24 * MB_INST], grouped[24 * MB_INST];
        for (int i = 0; i < 24; i++) {
          float *a = strips + i * MB_INST;
          rect_at(a, 4, 4 + i * 12, 138, 10, 0, 0.3, 0.6, 0.9, 0, 150, 300);
          if (i % 3 == 1) a[4] = 4;
          if (i % 3 == 2) {
            a[5] = 4;
            a[8] = a[9] = a[10] = a[14] = a[15] = 1;
            a[20] = q1[20];
          }
          memcpy(grouped + (i % 3 * 8 + i / 3) * MB_INST, a, MB_INST * sizeof(float));
        }
        gl_present(grouped, 24, 0, 0, 0);
        unsigned char *reference = pixels_of_fb(test_fb);
        gl_present(strips, 24, 0, 0, 0);
        unsigned char *interleaved = pixels_of_fb(test_fb);
        CHECK(memcmp(reference, interleaved, px_bytes) == 0);
        free(reference);
        free(interleaved);
        gl_layer_destroy(L1);
        gl_layer_destroy(L2);
        CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
        if (failed == f0) {
          printf("gles_render: frame_mail_layer_upright ok (top R=%d/%d/%d foot G=%d/%d/%d)\n", tops[0], tops[1], tops[2],
                 foots[0], foots[1], foots[2]);
        }
      }

      // A picture of the window's frame shown (ui's reveal: an id of MB_FRAME_SNAP_ID_MIN..MAX) at its size and scale
      // drawn with the window's adaptive glass and bare words as their state has them, read only: the picture the
      // frame shown, pixel for pixel, and no state moved on by it; a picture of a subtree of the very same size drawn
      // stateless, the window's state never taken.
      {
        int f0 = failed;
        const int L_FRAME = MB_FRAME_SNAP_ID_MIN, L_SUBTREE = MB_FRAME_SNAP_ID_MAX + 1;
        float wsc[4 * MB_INST];
        rect_at(wsc, 0.0, 0.0, 150.0, 300.0, 0, 0.05, 0.05, 0.06, 0, 150.0, 300.0);
        rect_at(wsc + MB_INST, 0.0, 0.0, 150.0, 100.0, 0, 0.95, 0.95, 0.95, 0, 150.0, 300.0);
        liquid_at(wsc + 2 * MB_INST, 20.0, 40.0, 110.0, 50.0, 25.0, -1, 150.0, 300.0, 0);
        // (bare adaptive words over the band's edge, their own state's)
        float *bw = wsc + 3 * MB_INST;
        rect_at(bw, 40.0, 92.0, 40.0, 12.0, 7, 0.1, 0.1, 0.1, 0, 150.0, 300.0);
        bw[6] = 7.0f;
        bw[21] = 60.0f;
        bw[22] = 98.0f;
        bw[23] = -3.0f;
        glass_forget(); canvas_lost();
        gl_adaptive_reset();
        double saved_dt = ad_fixed_dt;
        gl_set_fixed_dt(1.0 / 60.0);
        // (settled over the light band, then the band moved off them: caught as their states ease to the dark)
        float drawn[4 * MB_INST];
        for (int i = 0; i < 64; i++) {
          if (i == 60) wsc[MB_INST + 1] = 200.0f;
          memcpy(drawn, wsc, sizeof drawn);
          gl_dirty_add(0, 0, 150, 300);
          gl_present(drawn, 4, 0.0, 0.0, 0.0);
        }
        unsigned char *shown = pixels_of_fb(test_fb);
        int veil_held = 0;
        for (int k = 0; k < MB_VEIL_MAX; k++) veil_held += veil_slots[k].who == 7.0f;
        CHECK(veil_held == 1);
        mb_ad_slot slots_was[MB_ADAPTIVE_MAX];
        mb_veil_slot veils_was[MB_VEIL_MAX];
        memcpy(slots_was, ad_slots, sizeof slots_was);
        memcpy(veils_was, veil_slots, sizeof veils_was);
        CHECK(gl_layer_render(L_FRAME, fb_w, fb_h, cur_scale, wsc, 4) == 1);
        // (drawn with the window's adaptive states (their boxes bound), none of them moved on)
        int frame_ad_n = gad_n;
        CHECK(frame_ad_n > 0);
        CHECK(memcmp(slots_was, ad_slots, sizeof slots_was) == 0);
        CHECK(memcmp(veils_was, veil_slots, sizeof veils_was) == 0);
        // (a subtree's picture the very same size and scale: stateless, the window's state untouched)
        CHECK(gl_layer_render(L_SUBTREE, fb_w, fb_h, cur_scale, wsc, 4) == 1);
        CHECK(gad_n == 0);
        CHECK(memcmp(slots_was, ad_slots, sizeof slots_was) == 0);
        CHECK(memcmp(veils_was, veil_slots, sizeof veils_was) == 0);
        float wq[MB_INST];
        rect_at(wq, 0.0, 0.0, 150.0, 300.0, 4, 1.0, 1.0, 1.0, (double)(MB_LAYER_TEX + L_FRAME), 150.0, 300.0);
        wq[12] = 0.0; wq[13] = 0.0; wq[14] = 1.0; wq[15] = 1.0;
        gl_present(wq, 1, 0.0, 0.0, 0.0);
        unsigned char *pic = pixels_of_fb(test_fb);
        int md = max_pixel_diff(shown, pic, (size_t)fb_w * (size_t)fb_h * 4u);
        CHECK(md <= 2);
        free(shown);
        free(pic);
        gl_layer_destroy(L_FRAME);
        gl_layer_destroy(L_SUBTREE);
        gl_set_fixed_dt(saved_dt);
        glass_forget(); canvas_lost();
        gl_adaptive_reset();
        CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
        if (failed == f0) printf("gles_render: frame_picture_layer_adaptive_read_only ok (max diff %d, states %d)\n", md, frame_ad_n);
        else fprintf(stderr, "frame_picture_layer_adaptive_read_only: max diff %d, states %d\n", md, frame_ad_n);
      }

      // Custom fragment shader + RGBA16F ping-pong + top-left UV + self-aliasing & invalid-shader guards.
      {
        int f0 = failed;
        const int LA = 4000010, LB = 4000011;
        CHECK(gl_shader_create(10, "invalid glsl syntax !!!") == 0);
        const char *g1 =
            "vec4 invar_frag(vec2 uv) {\n"
            "  return vec4(-0.5, 0.25, uv.x, uv.y);\n"
            "}\n";
        const char *g2 =
            "vec4 invar_frag(vec2 uv) {\n"
            "  vec4 p = invar_tex0(uv);\n"
            "  float g = uv.y < 0.5 ? (p.g + invar_u(0).x) : p.a;\n"
            "  return vec4(p.r + 1.0, g, p.b, 1.0);\n"
            "}\n";
        CHECK(gl_shader_create(11, g1) == 1);
        CHECK(gl_shader_create(12, g2) == 1);
        CHECK(gl_shader_run(11, LA, 160, 120, NULL, 0, NULL, 0, 1) == 1);
        int32_t self_tid[1] = {MB_LAYER_TEX + LB};
        CHECK(gl_shader_run(12, LB, 160, 120, NULL, 0, self_tid, 1, 0) == 0);
        double u2[4] = {0.25, 0.0, 0.0, 0.0};
        int32_t in_a[1] = {MB_LAYER_TEX + LA};
        CHECK(gl_shader_run(12, LB, 160, 120, u2, 4, in_a, 1, 0) == 1);

        float q[MB_INST];
        rect_at(q, 0.0, 0.0, 80.0, 60.0, 4, 1.0, 1.0, 1.0, (double)(MB_LAYER_TEX + LB), 150.0, 300.0);
        q[12] = 0.0; q[13] = 0.0; q[14] = 1.0; q[15] = 1.0;
        gl_present(q, 1, 0.0, 0.0, 0.0);
        unsigned char *pp = pixels_of_fb(test_fb);
        const unsigned char *p_tl = pp + ((size_t)(fb_h - 1 - 12) * (size_t)fb_w + 16) * 4u;
        const unsigned char *p_tr = pp + ((size_t)(fb_h - 1 - 12) * (size_t)fb_w + 144) * 4u;
        const unsigned char *p_bl = pp + ((size_t)(fb_h - 1 - 108) * (size_t)fb_w + 16) * 4u;
        // On Mesa llvmpipe (which supports EXT_color_buffer_float), R~128; if f16 unsupported, R~255.
        int expect_r_lo = gl_f16_rt_ok ? 120 : 245;
        int expect_r_hi = gl_f16_rt_ok ? 136 : 255;
        CHECK(p_tl[0] >= expect_r_lo && p_tl[0] <= expect_r_hi && p_tl[1] >= 120 && p_tl[1] <= 136 && p_tl[2] <= 40);
        CHECK(p_tr[0] >= expect_r_lo && p_tr[0] <= expect_r_hi && p_tr[1] >= 120 && p_tr[1] <= 136 && p_tr[2] >= 215);
        CHECK(p_bl[0] >= expect_r_lo && p_bl[0] <= expect_r_hi && p_bl[1] >= 215 && p_bl[2] <= 40);
        int tl0 = p_tl[0], tl1 = p_tl[1], tl2 = p_tl[2], tr2 = p_tr[2], bl1 = p_bl[1];
        free(pp);

        // Verify gl_layer_read_rgba on both RGBA8 (LB) and RGBA16F (LA), including top-down Y-flip,
        // f16 [-0.5..1.0] clamping, short-buffer rejection, and GL read-FBO / pack-alignment restore.
        {
          size_t need = (size_t)160 * 120 * 4u;
          uint8_t *rb = (uint8_t *)calloc(need, 1);
          CHECK(rb != NULL);
          CHECK(gl_layer_read_rgba(LB, rb, (int32_t)(need - 1)) == 0);
          CHECK(gl_layer_read_rgba(999999, rb, (int32_t)need) == 0);
          GLint rfb_before = 0, align_before = 0;
          glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &rfb_before);
          glGetIntegerv(GL_PACK_ALIGNMENT, &align_before);
          CHECK(gl_layer_read_rgba(LB, rb, (int32_t)need) == (int32_t)need);
          // Top-left (16, 12) vs top-right (144, 12) vs bottom-left (16, 108) in top-down RGBA8:
          const uint8_t *b_tl = rb + ((size_t)12 * 160u + 16u) * 4u;
          const uint8_t *b_tr = rb + ((size_t)12 * 160u + 144u) * 4u;
          const uint8_t *b_bl = rb + ((size_t)108 * 160u + 16u) * 4u;
          CHECK(b_tl[0] >= expect_r_lo && b_tl[0] <= expect_r_hi && b_tl[1] >= 120 && b_tl[1] <= 136 && b_tl[2] <= 40 && b_tl[3] == 255);
          CHECK(b_tr[2] >= 215 && b_bl[1] >= 215);
          // Readback of RGBA16F layer LA: g1 returns (-0.5, 0.25, uv.x, uv.y) -> R clamped to 0, G ~64, B ~25/230, A ~25/230.
          CHECK(gl_layer_read_rgba(LA, rb, (int32_t)need) == (int32_t)need);
          const uint8_t *a_tl = rb + ((size_t)12 * 160u + 16u) * 4u;
          const uint8_t *a_bl = rb + ((size_t)108 * 160u + 16u) * 4u;
          CHECK(a_tl[0] == 0 && a_tl[1] >= 58 && a_tl[1] <= 70 && a_tl[2] <= 40 && a_tl[3] <= 40);
          CHECK(a_bl[0] == 0 && a_bl[3] >= 215);
          GLint rfb_after = 0, align_after = 0;
          glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &rfb_after);
          glGetIntegerv(GL_PACK_ALIGNMENT, &align_after);
          CHECK(rfb_after == rfb_before && align_after == align_before);
          free(rb);
        }

        // gl_layer_upload_rgba: top-down tightly packed premultiplied RGBA8 in, the same bytes back out of
        // gl_layer_read_rgba (row order and channel order), sampled upright by a kind-4 instance, alpha kept 8-bit
        // and composited premultiplied over what is beneath, resize, guards, f16 refusal and GL unpack state restore.
        {
          const int LU = 4000030;
          // 2x2: top-left red, top-right green, bottom-left blue, bottom-right white
          const uint8_t quad[16] = {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255};
          CHECK(gl_layer_upload_rgba(0, 2, 2, quad, 16) == 0);
          CHECK(gl_layer_upload_rgba(LU, 0, 2, quad, 16) == 0);
          CHECK(gl_layer_upload_rgba(LU, 2, -1, quad, 16) == 0);
          CHECK(gl_layer_upload_rgba(LU, 2, 2, quad, 15) == 0);
          CHECK(gl_layer_upload_rgba(LU, 2, 2, NULL, 16) == 0);
          CHECK(gl_layer_upload_rgba(LU, 16385, 1, quad, 16) == 0);
          CHECK(mb_layer_gl_tex(LU) == 0);
          if (gl_f16_rt_ok) CHECK(gl_layer_upload_rgba(LA, 2, 2, quad, 16) == 0);
          GLint align_before = 0, tex_before = 0;
          glPixelStorei(GL_UNPACK_ALIGNMENT, 8);
          glGetIntegerv(GL_UNPACK_ALIGNMENT, &align_before);
          glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex_before);
          CHECK(gl_layer_upload_rgba(LU, 2, 2, quad, 16) == 1);
          GLint align_after = 0, tex_after = 0;
          glGetIntegerv(GL_UNPACK_ALIGNMENT, &align_after);
          glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex_after);
          CHECK(align_after == 8 && tex_after == tex_before);
          glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
          uint8_t back[16];
          memset(back, 0, sizeof back);
          CHECK(gl_layer_read_rgba(LU, back, 16) == 16);
          CHECK(memcmp(back, quad, 16) == 0);
          // A resize past GL_MAX_TEXTURE_SIZE, or whose new texture cannot be made, returns 0 and leaves the 2x2
          // layer's pixels (and the bound read/draw framebuffers) as they were.
          GLint max_tex = 0;
          glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_tex);
          if (max_tex > 0 && max_tex < 16384) {
            size_t over_n = (size_t)(max_tex + 1) * 4u;
            uint8_t *over = (uint8_t *)calloc(over_n, 1);
            CHECK(over && gl_layer_upload_rgba(LU, max_tex + 1, 1, over, (int32_t)over_n) == 0);
            free(over);
          }
          GLint rfb_before = 0, dfb_before = 0;
          glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &rfb_before);
          glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &dfb_before);
          const uint8_t wide[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
          gl_test_fail_layer_alloc = 1;
          CHECK(gl_layer_upload_rgba(LU, 3, 1, wide, 12) == 0);
          CHECK(gl_test_fail_layer_alloc == 0);
          gl_test_fail_layer_alloc = 0;
          memset(back, 0, sizeof back);
          CHECK(gl_layer_read_rgba(LU, back, 16) == 16);
          CHECK(memcmp(back, quad, 16) == 0);
          GLint rfb_after = 0, dfb_after = 0;
          glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &rfb_after);
          glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &dfb_after);
          CHECK(rfb_after == rfb_before && dfb_after == dfb_before);
          // a new layer refused the same way is not kept under its id
          gl_test_fail_layer_alloc = 1;
          CHECK(gl_layer_upload_rgba(LU + 1, 2, 2, quad, 16) == 0);
          gl_test_fail_layer_alloc = 0;
          CHECK(mb_layer_gl_tex(LU + 1) == 0);
          // Drawn upright: an 80x60 pt (160x120 px) kind-4 rect over the whole 2x2 picture.
          float qu[MB_INST];
          rect_at(qu, 0.0, 0.0, 80.0, 60.0, 4, 1.0, 1.0, 1.0, (double)(MB_LAYER_TEX + LU), 150.0, 300.0);
          qu[12] = 0.0; qu[13] = 0.0; qu[14] = 1.0; qu[15] = 1.0;
          gl_present(qu, 1, 0.0, 0.0, 0.0);
          unsigned char *up = pixels_of_fb(test_fb);
          const unsigned char *u_tl = up + ((size_t)(fb_h - 1 - 8) * (size_t)fb_w + 8) * 4u;
          const unsigned char *u_tr = up + ((size_t)(fb_h - 1 - 8) * (size_t)fb_w + 150) * 4u;
          const unsigned char *u_bl = up + ((size_t)(fb_h - 1 - 110) * (size_t)fb_w + 8) * 4u;
          const unsigned char *u_br = up + ((size_t)(fb_h - 1 - 110) * (size_t)fb_w + 150) * 4u;
          CHECK(u_tl[0] >= 245 && u_tl[1] <= 10 && u_tl[2] <= 10);
          CHECK(u_tr[0] <= 10 && u_tr[1] >= 245 && u_tr[2] <= 10);
          CHECK(u_bl[0] <= 10 && u_bl[1] <= 10 && u_bl[2] >= 245);
          CHECK(u_br[0] >= 245 && u_br[1] >= 245 && u_br[2] >= 245);
          free(up);
          // Resize to 3x1 with per-pixel alpha 0 / 128 / 255 (premultiplied blue): kept exactly, and composited
          // over a red ground as premultiplied: alpha 0 leaves red, 128 mixes, 255 covers it.
          const uint8_t row3[12] = {0, 0, 0, 0, 0, 0, 128, 128, 0, 0, 255, 255};
          CHECK(gl_layer_upload_rgba(LU, 3, 1, row3, 12) == 1);
          CHECK(gl_layer_read_rgba(LU, back, 8) == 0);
          CHECK(gl_layer_read_rgba(LU, back, 12) == 12);
          CHECK(memcmp(back, row3, 12) == 0);
          rect_at(qu, 0.0, 0.0, 90.0, 30.0, 4, 1.0, 1.0, 1.0, (double)(MB_LAYER_TEX + LU), 150.0, 300.0);
          qu[12] = 0.0; qu[13] = 0.0; qu[14] = 1.0; qu[15] = 1.0;
          gl_present(qu, 1, 1.0, 0.0, 0.0);
          up = pixels_of_fb(test_fb);
          const unsigned char *a0 = up + ((size_t)(fb_h - 1 - 30) * (size_t)fb_w + 10) * 4u;
          const unsigned char *a5 = up + ((size_t)(fb_h - 1 - 30) * (size_t)fb_w + 90) * 4u;
          const unsigned char *a1 = up + ((size_t)(fb_h - 1 - 30) * (size_t)fb_w + 170) * 4u;
          CHECK(a0[0] >= 250 && a0[1] <= 4 && a0[2] <= 4);
          CHECK(a5[0] >= 117 && a5[0] <= 137 && a5[1] <= 4 && a5[2] >= 118 && a5[2] <= 138);
          CHECK(a1[0] <= 4 && a1[1] <= 4 && a1[2] >= 250);
          int mid_r = a5[0], mid_b = a5[2];
          free(up);
          gl_layer_destroy(LU);
          CHECK(gl_layer_read_rgba(LU, back, 16) == 0);
          CHECK(glGetError() == GL_NO_ERROR);
          if (failed == f0) printf("gles_render: layer_upload_rgba ok (half alpha over red = %d/0/%d)\n", mid_r, mid_b);
        }

        gl_shader_destroy(11);
        gl_shader_destroy(12);
        gl_layer_destroy(LA);
        gl_layer_destroy(LB);
        {
          uint8_t tiny[4];
          CHECK(gl_layer_read_rgba(LB, tiny, 4) == 0);
        }
        CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
        if (failed == f0) {
          printf("gles_render: custom_shader_f16_ping_pong ok (f16=%d tl=%d/%d/%d trB=%d blG=%d)\n",
                 gl_f16_rt_ok, tl0, tl1, tl2, tr2, bl1);
        }
      }

      // Custom shader RGBA16F transient GL_OUT_OF_MEMORY vs permanent format unavailability:
      // OOM must stick per-layer until resize (no per-frame realloc thrashing) without poisoning
      // gl_f16_rt_ok for other layers; non-OOM errors must cache gl_f16_rt_ok = 0 globally.
      {
        int f0 = failed;
        const int LOOM_A = 4000020, LOOM_B = 4000021, LOOM_C = 4000022;
        const char *gs = "vec4 invar_frag(vec2 uv) { return vec4(uv, 0.5, 1.0); }\n";
        CHECK(gl_shader_create(20, gs) == 1);
        int saved_f16_ok = gl_f16_rt_ok;
        gl_f16_rt_ok = -1;

        // 1. Transient GL_OUT_OF_MEMORY on LOOM_A -> falls back to RGBA8, leaves gl_f16_rt_ok unpoisoned.
        sim_f16_2d_err = GL_OUT_OF_MEMORY;
        sim_f16_2d_calls = 0;
        sim_rgba8_2d_calls = 0;
        CHECK(gl_shader_run(20, LOOM_A, 64, 64, NULL, 0, NULL, 0, 1) == 1);
        CHECK(sim_f16_2d_calls == 1 && sim_rgba8_2d_calls == 1);
        CHECK(gl_f16_rt_ok != 0);

        // 2. Subsequent runs on LOOM_A at same size stay stably on RGBA8 (0 reallocations, no thrashing).
        sim_f16_2d_err = GL_NO_ERROR;
        sim_f16_2d_calls = 0;
        sim_rgba8_2d_calls = 0;
        CHECK(gl_shader_run(20, LOOM_A, 64, 64, NULL, 0, NULL, 0, 1) == 1);
        CHECK(sim_f16_2d_calls == 0 && sim_rgba8_2d_calls == 0);

        // 3. Another layer LOOM_B still attempts RGBA16F because gl_f16_rt_ok was NOT poisoned.
        sim_f16_2d_calls = 0;
        sim_rgba8_2d_calls = 0;
        CHECK(gl_shader_run(20, LOOM_B, 64, 64, NULL, 0, NULL, 0, 1) == 1);
        CHECK(sim_f16_2d_calls == 1);

        // 4. Resizing LOOM_A clears L->f16_oom and retries RGBA16F once.
        sim_f16_2d_calls = 0;
        CHECK(gl_shader_run(20, LOOM_A, 128, 64, NULL, 0, NULL, 0, 1) == 1);
        CHECK(sim_f16_2d_calls == 1);

        // 5. Permanent format error (GL_INVALID_ENUM) caches gl_f16_rt_ok = 0 globally.
        gl_f16_rt_ok = -1;
        sim_f16_2d_err = GL_INVALID_ENUM;
        sim_f16_2d_calls = 0;
        sim_rgba8_2d_calls = 0;
        CHECK(gl_shader_run(20, LOOM_C, 64, 64, NULL, 0, NULL, 0, 1) == 1);
        CHECK(sim_f16_2d_calls == 1 && sim_rgba8_2d_calls == 1);
        CHECK(gl_f16_rt_ok == 0);
        sim_f16_2d_err = GL_NO_ERROR;
        sim_f16_2d_calls = 0;
        sim_rgba8_2d_calls = 0;
        CHECK(gl_shader_run(20, LOOM_C, 96, 64, NULL, 0, NULL, 0, 1) == 1);
        CHECK(sim_f16_2d_calls == 0 && sim_rgba8_2d_calls == 1);

        gl_shader_destroy(20);
        gl_layer_destroy(LOOM_A);
        gl_layer_destroy(LOOM_B);
        gl_layer_destroy(LOOM_C);
        gl_f16_rt_ok = saved_f16_ok;
        CHECK(glGetError() == GL_NO_ERROR);
        CHECK(mb_render_take_gpu_error() == 1);
        CHECK(mb_render_take_gpu_error() == 0);
        if (failed == f0) {
          printf("gles_render: custom_shader_f16_oom_guard ok\n");
        }
      }

      // Scratch glass level floor (512px) & aligned shrink hysteresis: opening a floating card
      // above a small pill must not trigger cold 5-FBO rebuilds or idle shrink oscillation.
      {
        int f0 = failed;
        glass_free();
        int prev_fb_w = fb_w, prev_fb_h = fb_h;
        fb_w = 1080;
        fb_h = 2400;
        levels_rebuilt = 0;

        ensure_levels(1000, 172);
        CHECK(levels_rebuilt == 1);
        CHECK(lv_w >= 1000 && lv_h == 512);

        // Opening an attach card (360px tall) fits inside the 512px floor with 0 rebuilds.
        ensure_levels(720, 360);
        CHECK(levels_rebuilt == 1);

        // Full-screen sheet grows lv, then MB_GLASS_IDLE frames of small pill shrinks back to aligned 512px floor.
        ensure_levels(1080, 2400);
        CHECK(levels_rebuilt == 2 && lv_h == 2400);
        int reb_before_shrink = levels_rebuilt;
        for (int i = 0; i < MB_GLASS_IDLE; i++) {
          glass_drawn = 1;
          lv_frame_max_w = 1000;
          lv_frame_max_h = 172;
          glass_idle_tick();
        }
        CHECK(levels_rebuilt == reb_before_shrink + 1);
        CHECK(lv_w == 1024 && lv_h == 512);

        // Next MB_GLASS_IDLE frames of small pill must not shrink/oscillate further, and 360px card stays 0 rebuilds.
        int reb_after_shrink = levels_rebuilt;
        for (int i = 0; i < MB_GLASS_IDLE; i++) {
          glass_drawn = 1;
          lv_frame_max_w = 1000;
          lv_frame_max_h = 172;
          glass_idle_tick();
        }
        CHECK(levels_rebuilt == reb_after_shrink);
        ensure_levels(720, 360);
        CHECK(levels_rebuilt == reb_after_shrink);

        // A shrink runs after the frame was drawn. An OOM there must trim at that same boundary.
        ensure_levels(1080, 2400);
        storage_at = 3;
        storage_oom = storage_persistent = 1;
        storage_n = storage_lost = incomplete = storage_leaks = 0;
        glass_drawn = 1;
        lv_shrink_frames = MB_GLASS_IDLE - 1;
        lv_frame_max_w = lv_frame_max_h = 100;
        glass_idle_tick();
        storage_at = storage_oom = storage_persistent = 0;
        CHECK(storage_lost == 1 && incomplete == 1 && !lost_tex && !lost_fb);
        CHECK(!lv_w && !lv_h && !gl_oom_trim_pending);
        CHECK(mb_render_take_gpu_error() == 1);
        CHECK(!mb_render_take_gpu_error());
        CHECK(glGetError() == GL_NO_ERROR);

        glass_free();
        fb_w = prev_fb_w;
        fb_h = prev_fb_h;
        CHECK(glGetError() == GL_NO_ERROR);
        if (failed == f0) {
          printf("gles_render: glass_levels_floor_and_shrink_hysteresis ok\n");
        }
      }

      // 2-pass border_over / edge_after Porter-Duff inverse compensation parity vs single-pass
      // at 1x and 2x across: same-color, dark, semi-transparent bg + opaque/translucent border,
      // rounded parent clip (cover<1), plus unsplit leaf transparent border AA preservation.
      {
        int f0 = failed;
        double saved_w = cur_w, saved_h = cur_h, saved_sc = cur_scale;
        int max_diff_1x = 0, max_diff_2x = 0, leaf_mid_1x = 0;
        double scales[2] = {1.0, 2.0};
        for (int si = 0; si < 2; si++) {
          double sc = scales[si];
          cur_scale = sc;
          cur_w = (double)fb_w / sc;
          cur_h = (double)fb_h / sc;
          double bg_v = 25.0 / 255.0;
          float inst[16 * MB_INST];
          int n = 0;
          struct { double bg, bga, oc, oca; int rclip; } cards[5] = {
            { 242.0/255.0, 1.0, 242.0/255.0, 1.0,  0 },
            { 242.0/255.0, 1.0,  40.0/255.0, 1.0,  0 },
            { 242.0/255.0, 0.5,  40.0/255.0, 1.0,  0 }, // semi-transparent bg + opaque border
            { 242.0/255.0, 0.3, 123.0/255.0, 0.51, 0 }, // semi-transparent bg + translucent border
            { 242.0/255.0, 0.5,  40.0/255.0, 1.0,  1 }, // rounded parent clip (cover<1)
          };
          for (int i = 0; i < 5; i++) {
            double x = 4.0 + i * 28.0;
            float *p1 = inst + (n++) * MB_INST;
            rect_at(p1, x, 10.0, 24.0, 32.0, 0, cards[i].bg, cards[i].bg, cards[i].bg, 0, cur_w, cur_h);
            p1[4] = 7.0; p1[6] = 1.0; p1[11] = cards[i].bga; p1[15] = -cards[i].oca;
            p1[36] = p1[37] = p1[38] = p1[39] = 7.0;
            float *p2 = inst + (n++) * MB_INST;
            rect_at(p2, x, 10.0, 24.0, 32.0, 0, 0.0, 0.0, 0.0, 0, cur_w, cur_h);
            p2[4] = 7.0; p2[6] = 1.0; p2[11] = 0.0;
            p2[12] = cards[i].oc; p2[13] = cards[i].oc; p2[14] = cards[i].oc; p2[15] = cards[i].oca;
            p2[36] = p2[37] = p2[38] = p2[39] = 7.0;
            float *rf = inst + (n++) * MB_INST;
            rect_at(rf, x, 56.0, 24.0, 32.0, 0, cards[i].bg, cards[i].bg, cards[i].bg, 0, cur_w, cur_h);
            rf[4] = 7.0; rf[6] = 1.0; rf[11] = cards[i].bga;
            rf[12] = cards[i].oc; rf[13] = cards[i].oc; rf[14] = cards[i].oc; rf[15] = cards[i].oca;
            rf[36] = rf[37] = rf[38] = rf[39] = 7.0;
            if (cards[i].rclip) {
              float *arr[3] = {p1, p2, rf};
              double ys[3] = {10.0, 10.0, 56.0};
              for (int k = 0; k < 3; k++) {
                arr[k][16] = x + 0.5; arr[k][17] = ys[k] + 0.5;
                arr[k][18] = x + 23.5; arr[k][19] = ys[k] + 31.5;
                arr[k][24] = arr[k][25] = arr[k][26] = arr[k][27] = 8.0;
                round_clip_of(arr[k]);
              }
            }
          }
          // Leaf transparent border (bw=1, c2.a=0, no Pass 2) below reference row
          float *lf = inst + (n++) * MB_INST;
          rect_at(lf, 10.5, 110.0, 30.0, 32.0, 0, 242.0/255.0, 242.0/255.0, 242.0/255.0, 0, cur_w, cur_h);
          lf[4] = 8.0; lf[6] = 1.0; lf[11] = 1.0; lf[15] = 0.0;
          lf[36] = lf[37] = lf[38] = lf[39] = 8.0;

          glass_forget(); canvas_lost();
          gl_present(inst, n, bg_v, bg_v, bg_v);
          unsigned char *px = pixels_of_fb(test_fb);
          int md = 0;
          int y_top = (int)(8.0 * sc), y_bot = (int)(54.0 * sc), rh = (int)(36.0 * sc);
          int max_x = (int)(146.0 * sc);
          if (max_x > fb_w) max_x = fb_w;
          for (int dy = 0; dy < rh; dy++) {
            int row_top = fb_h - 1 - (y_top + dy);
            int row_bot = fb_h - 1 - (y_bot + dy);
            for (int x = 0; x < max_x; x++) {
              int d = abs((int)px[((size_t)row_top * (size_t)fb_w + (size_t)x) * 4u] -
                          (int)px[((size_t)row_bot * (size_t)fb_w + (size_t)x) * 4u]);
              if (d > md) md = d;
            }
          }
          if (si == 0) {
            int row_lf = fb_h - 1 - 126;
            leaf_mid_1x = px[((size_t)row_lf * (size_t)fb_w + 11u) * 4u];
            CHECK(leaf_mid_1x >= 120 && leaf_mid_1x <= 148);
          }
          free(px);
          if (si == 0) max_diff_1x = md; else max_diff_2x = md;
          CHECK(md <= 2);
        }
        cur_w = saved_w; cur_h = saved_h; cur_scale = saved_sc;
        CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
        if (failed == f0) {
          printf("gles_render: border_over_2pass_parity ok (max_diff_1x=%d max_diff_2x=%d leaf_aa=%d)\n",
                 max_diff_1x, max_diff_2x, leaf_mid_1x);
        }
      }

      // Cross-pane progressive glass cache isolation & lookahead across a hard pane seam:
      // Right-pane scrolling content + right-pane progressive scrim clipped to [seam, W] must NOT
      // poison a stationary left-pane progressive scrim clipped to [0, seam] (0 re-blurs, 0-byte diff),
      // while unclipped, rounded-clipped, or sub-pixel-straddling seams MUST conservatively invalidate.
      {
        int f0 = failed;
        double saved_w = cur_w, saved_h = cur_h, saved_sc = cur_scale;
        double scales[3] = {1.0, 2.0, 2.75};
        for (int si = 0; si < 3; si++) {
          double sc = scales[si];
          cur_scale = sc;
          cur_w = (double)fb_w / sc;
          cur_h = (double)fb_h / sc;
          double seam = 80.0; // exact pixel boundary at 1x (80), 2x (160), 2.75x (220)
          float sc0[8 * MB_INST], sc1[8 * MB_INST];
          int n = 0;
          // Right pane (drawn BEFORE left scrim, matching desktop Chat -> Sidebar paint order)
          rect_at(sc0 + n * MB_INST, seam, 0.0, cur_w - seam, cur_h, 0, 0.94, 0.95, 0.97, 0, cur_w, cur_h);
          sc0[n * MB_INST + 16] = seam; sc0[n * MB_INST + 18] = cur_w; n++;
          rect_at(sc0 + n * MB_INST, seam, 8.0, cur_w - seam, 36.0, 0, 0.25, 0.55, 0.90, 0, cur_w, cur_h);
          sc0[n * MB_INST + 16] = seam; sc0[n * MB_INST + 18] = cur_w; n++;
          // Right pane progressive scrim (tid=-1)
          rect_at(sc0 + n * MB_INST, seam, 0.0, cur_w - seam, 32.0, 5, 0.95, 0.95, 0.96, -1, cur_w, cur_h);
          sc0[n * MB_INST + 6] = 1.08; sc0[n * MB_INST + 7] = 8.0; sc0[n * MB_INST + 11] = 0.2;
          sc0[n * MB_INST + 15] = 1.0; sc0[n * MB_INST + 16] = seam; sc0[n * MB_INST + 18] = cur_w;
          sc0[n * MB_INST + 22] = -1.0; sc0[n * MB_INST + 54] = 32.0; sc0[n * MB_INST + 55] = 16.0; n++;
          // Left pane (stationary content + progressive scrim tid=-2)
          rect_at(sc0 + n * MB_INST, 0.0, 0.0, seam, cur_h, 0, 0.90, 0.91, 0.93, 0, cur_w, cur_h);
          sc0[n * MB_INST + 16] = 0.0; sc0[n * MB_INST + 18] = seam; n++;
          rect_at(sc0 + n * MB_INST, 4.0, 6.0, seam - 8.0, 24.0, 0, 0.85, 0.30, 0.30, 0, cur_w, cur_h);
          sc0[n * MB_INST + 16] = 0.0; sc0[n * MB_INST + 18] = seam; n++;
          rect_at(sc0 + n * MB_INST, 0.0, 0.0, seam, 32.0, 5, 0.95, 0.95, 0.96, -2, cur_w, cur_h);
          sc0[n * MB_INST + 6] = 1.08; sc0[n * MB_INST + 7] = 8.0; sc0[n * MB_INST + 11] = 0.2;
          sc0[n * MB_INST + 15] = 1.0; sc0[n * MB_INST + 16] = 0.0; sc0[n * MB_INST + 18] = seam;
          sc0[n * MB_INST + 22] = -1.0; sc0[n * MB_INST + 54] = 32.0; sc0[n * MB_INST + 55] = 16.0; n++;

          memcpy(sc1, sc0, (size_t)n * MB_INST * sizeof(float));
          sc1[1 * MB_INST + 1] = 18.0; // scroll right-pane content vertically

          glass_forget(); canvas_lost();
          lookahead_force_off = 0;
          lookahead_batched = 0;
          int b0 = blurs_made;
          gl_present(sc0, n, 1.0, 1.0, 1.0);
          CHECK(blurs_made - b0 == 2);

          int b1 = blurs_made;
          gl_present(sc1, n, 1.0, 1.0, 1.0);
          CHECK(blurs_made - b1 == 1); // ONLY right pane re-blurred; stationary left pane hit cache!
          unsigned char *px_cached = pixels_of_fb(test_fb);

          glass_forget(); canvas_lost();
          gl_present(sc1, n, 1.0, 1.0, 1.0);
          unsigned char *px_cold = pixels_of_fb(test_fb);
          CHECK(memcmp(px_cached, px_cold, (size_t)fb_w * (size_t)fb_h * 4u) == 0);
          free(px_cached);
          free(px_cold);

          // Safety A: unclipped neighbor touching x = seam MUST invalidate left pane (2 blurs)
          float sc_unc0[8 * MB_INST], sc_unc1[8 * MB_INST];
          memcpy(sc_unc0, sc0, (size_t)n * MB_INST * sizeof(float));
          sc_unc0[1 * MB_INST + 16] = 0.0; // remove hard clip at seam
          memcpy(sc_unc1, sc_unc0, (size_t)n * MB_INST * sizeof(float));
          sc_unc1[1 * MB_INST + 8] = 0.90; // change color
          // (what reaches looks at alone: the left pane's own ground, an opaque rect over all its capture, not taken as
          // the floor under it, under_floor_of)
          under_floor_off = 1;
          glass_forget(); canvas_lost();
          gl_present(sc_unc0, n, 1.0, 1.0, 1.0);
          int bu = blurs_made;
          gl_present(sc_unc1, n, 1.0, 1.0, 1.0);
          CHECK(blurs_made - bu == 2);
          under_floor_off = 0;
          // (the floor on: the left pane's ground covers its capture whole, the neighbour before it none of it: the left
          // pane's blur kept, the frame as drawn cold)
          glass_forget(); canvas_lost();
          gl_present(sc_unc0, n, 1.0, 1.0, 1.0);
          bu = blurs_made;
          gl_present(sc_unc1, n, 1.0, 1.0, 1.0);
          CHECK(blurs_made - bu == 1);
          {
            unsigned char *pk = pixels_of_fb(test_fb);
            glass_forget(); canvas_lost();
            gl_present(sc_unc1, n, 1.0, 1.0, 1.0);
            unsigned char *pc = pixels_of_fb(test_fb);
            CHECK(memcmp(pk, pc, (size_t)fb_w * (size_t)fb_h * 4u) == 0);
            free(pk);
            free(pc);
          }

          // Safety B: rounded-clipped neighbor at x = seam MUST conservatively invalidate left pane (2 blurs)
          float sc_rnd0[8 * MB_INST], sc_rnd1[8 * MB_INST];
          memcpy(sc_rnd0, sc0, (size_t)n * MB_INST * sizeof(float));
          sc_rnd0[1 * MB_INST + 24] = sc_rnd0[1 * MB_INST + 25] = sc_rnd0[1 * MB_INST + 26] = sc_rnd0[1 * MB_INST + 27] = 6.0;
          round_clip_of(sc_rnd0 + 1 * MB_INST);
          memcpy(sc_rnd1, sc_rnd0, (size_t)n * MB_INST * sizeof(float));
          sc_rnd1[1 * MB_INST + 8] = 0.90;
          under_floor_off = 1;
          glass_forget(); canvas_lost();
          gl_present(sc_rnd0, n, 1.0, 1.0, 1.0);
          int br = blurs_made;
          gl_present(sc_rnd1, n, 1.0, 1.0, 1.0);
          CHECK(blurs_made - br == 2);
          under_floor_off = 0;
          glass_forget(); canvas_lost();
          gl_present(sc_rnd0, n, 1.0, 1.0, 1.0);
          br = blurs_made;
          gl_present(sc_rnd1, n, 1.0, 1.0, 1.0);
          CHECK(blurs_made - br == 1);
          {
            unsigned char *pk = pixels_of_fb(test_fb);
            glass_forget(); canvas_lost();
            gl_present(sc_rnd1, n, 1.0, 1.0, 1.0);
            unsigned char *pc = pixels_of_fb(test_fb);
            CHECK(memcmp(pk, pc, (size_t)fb_w * (size_t)fb_h * 4u) == 0);
            free(pk);
            free(pc);
          }

          // Safety C (2.75x): non-pixel-aligned seam 79.4 (ceil(79.4*2.75)=219, px 218 center=79.4545>79.4) MUST invalidate
          if (si == 2) {
            double fseam = 79.4;
            float sf0[8 * MB_INST], sf1[8 * MB_INST];
            memcpy(sf0, sc0, (size_t)n * MB_INST * sizeof(float));
            sf0[0 * MB_INST + 0] = fseam; sf0[0 * MB_INST + 2] = cur_w - fseam; sf0[0 * MB_INST + 16] = fseam;
            sf0[1 * MB_INST + 0] = fseam; sf0[1 * MB_INST + 2] = cur_w - fseam; sf0[1 * MB_INST + 16] = fseam;
            sf0[2 * MB_INST + 0] = fseam; sf0[2 * MB_INST + 2] = cur_w - fseam; sf0[2 * MB_INST + 16] = fseam;
            sf0[3 * MB_INST + 2] = fseam; sf0[3 * MB_INST + 18] = fseam;
            sf0[4 * MB_INST + 2] = fseam - 8.0; sf0[4 * MB_INST + 18] = fseam;
            sf0[5 * MB_INST + 2] = fseam; sf0[5 * MB_INST + 18] = fseam;
            memcpy(sf1, sf0, (size_t)n * MB_INST * sizeof(float));
            sf1[1 * MB_INST + 8] = 0.95; sf1[1 * MB_INST + 9] = 0.15; sf1[1 * MB_INST + 10] = 0.15;
            glass_forget(); canvas_lost();
            gl_present(sf0, n, 1.0, 1.0, 1.0);
            int bf = blurs_made;
            gl_present(sf1, n, 1.0, 1.0, 1.0);
            CHECK(blurs_made - bf == 2);
            unsigned char *pf_cached = pixels_of_fb(test_fb);
            glass_forget(); canvas_lost();
            gl_present(sf1, n, 1.0, 1.0, 1.0);
            unsigned char *pf_cold = pixels_of_fb(test_fb);
            CHECK(memcmp(pf_cached, pf_cold, (size_t)fb_w * (size_t)fb_h * 4u) == 0);
            free(pf_cached);
            free(pf_cold);
          }
        }
        // Safety D: cross-pane kind-8 content lens blurring right-clipped child into left glass
        {
          cur_scale = 2.0; cur_w = (double)fb_w / 2.0; cur_h = (double)fb_h / 2.0;
          float a[3 * MB_INST];
          rect_at(a, 0, 0, cur_w, cur_h, 8, 1, 1, 1, 0, cur_w, cur_h); a[7] = 6.0; a[12] = 1.0;
          float *c = a + MB_INST;
          rect_at(c, 77, 0, 42, 100, 0, 1, 0, 0, 0, cur_w, cur_h); c[16] = 80.0;
          float *g = c + MB_INST;
          rect_at(g, 0, 0, 80, 90, 5, 1, 1, 1, -1, cur_w, cur_h);
          g[6] = 1.08; g[7] = 8.0; g[11] = 0.2; g[15] = 1.0; g[18] = 80.0;
          g[22] = -1.0; g[54] = 90.0; g[55] = 45.0;
          glass_forget(); canvas_lost();
          gl_present(a, 3, 1.0, 1.0, 1.0);
          c[8] = 0.0; c[10] = 1.0;
          int bl0 = blurs_made;
          gl_present(a, 3, 1.0, 1.0, 1.0);
          CHECK(blurs_made - bl0 == 1);
          unsigned char *warm = pixels_of_fb(test_fb);
          glass_forget(); canvas_lost();
          int bl1 = blurs_made;
          gl_present(a, 3, 1.0, 1.0, 1.0);
          CHECK(blurs_made - bl1 == 1);
          unsigned char *cold = pixels_of_fb(test_fb);
          CHECK(memcmp(warm, cold, (size_t)fb_w * (size_t)fb_h * 4u) == 0);
          free(warm); free(cold);
        }

        // Safety E: upstream progressive glass widened by bare adaptive text propagates to downstream glass
        {
          cur_scale = 2.0; cur_w = (double)fb_w / 2.0; cur_h = (double)fb_h / 2.0;
          float a[4 * MB_INST];
          float *c = a;
          rect_at(c, 80, 0, 60, 100, 0, 1, 0, 0, 0, cur_w, cur_h); c[16] = 80.0;
          float *g = c + MB_INST;
          rect_at(g, 0, 0, 80, 90, 5, 1, 1, 1, -1, cur_w, cur_h);
          g[6] = 1.08; g[7] = 8.0; g[11] = 0.2; g[15] = 1.0; g[18] = 80.0;
          g[22] = -1.0; g[54] = 90.0; g[55] = 45.0;
          float *t = g + MB_INST;
          rect_at(t, 105, 30, 16, 16, 7, 1, 1, 1, 0, cur_w, cur_h);
          t[6] = 17.0; t[14] = 16.0; t[15] = 16.0; t[21] = 113.0; t[22] = 38.0; t[23] = -(8.0 * 4096.0 + 8.0);
          float *gg = t + MB_INST;
          memcpy(gg, g, MB_INST * sizeof(float)); gg[20] = -2.0;
          glass_forget(); canvas_lost();
          gl_present(a, 4, 1.0, 1.0, 1.0);
          // (to a colour of the same WCAG (linear) luminance: the words' veil, which eases over frames and holds its
          // side, keeps its state, so the frame drawn warm can be the cold one to the byte; the soft edge's sharp core
          // shows the words the change itself, so red to blue would move the veil)
          c[8] = 0.0; c[9] = 0.5806; c[10] = 0.0;
          int bb0 = blurs_made;
          gl_present(a, 4, 1.0, 1.0, 1.0);
          CHECK(blurs_made - bb0 == 2);
          unsigned char *warm = pixels_of_fb(test_fb);
          glass_forget(); canvas_lost();
          int bb1 = blurs_made;
          gl_present(a, 4, 1.0, 1.0, 1.0);
          CHECK(blurs_made - bb1 == 2);
          unsigned char *cold = pixels_of_fb(test_fb);
          CHECK(memcmp(warm, cold, (size_t)fb_w * (size_t)fb_h * 4u) == 0);
          free(warm); free(cold);
        }

        // Safety F: 6-step overlapping progressive glass chain must invalidate all 6 layers (backward scan + fail-closed)
        {
          cur_scale = 2.0; cur_w = (double)fb_w / 2.0; cur_h = (double)fb_h / 2.0;
          float a[7 * MB_INST];
          float *c = a;
          rect_at(c, 100, 0, 1, 100, 0, 1, 0, 0, 0, cur_w, cur_h);
          c[16] = 100.0; c[18] = 101.0;
          for (int j = 0; j < 6; j++) {
            float *g = a + (j + 1) * MB_INST;
            double x = 100.0 + (double)j;
            rect_at(g, x, 0, 2, 90, 5, 1, 1, 1, -1.0 - (double)j, cur_w, cur_h);
            g[6] = 1.0; g[7] = 3.0; g[11] = 0.0; g[15] = 1.0;
            g[16] = x; g[18] = x + 2.0; g[22] = -1.0; g[54] = 90.0; g[55] = 45.0;
          }
          glass_forget(); canvas_lost();
          gl_present(a, 7, 1.0, 1.0, 1.0);
          c[8] = 0.0; c[10] = 1.0;
          int bc0 = blurs_made;
          gl_present(a, 7, 1.0, 1.0, 1.0);
          CHECK(blurs_made - bc0 == 6);
          unsigned char *warm = pixels_of_fb(test_fb);
          glass_forget(); canvas_lost();
          int bc1 = blurs_made;
          gl_present(a, 7, 1.0, 1.0, 1.0);
          CHECK(blurs_made - bc1 == 6);
          unsigned char *cold = pixels_of_fb(test_fb);
          CHECK(memcmp(warm, cold, (size_t)fb_w * (size_t)fb_h * 4u) == 0);
          free(warm); free(cold);
        }

        // Safety G: forward-order 6-hop glass chain converges (0 re-blurs on static redraw) and propagates far-end edits
        {
          cur_scale = 2.0; cur_w = (double)fb_w / 2.0; cur_h = (double)fb_h / 2.0;
          float a[8 * MB_INST];
          float *c = a;
          rect_at(c, 106, 0, 1, 100, 0, 1, 0, 0, 0, cur_w, cur_h);
          c[16] = 106.0; c[18] = 107.0;
          for (int j = 0; j < 6; j++) {
            float *g = a + (j + 1) * MB_INST;
            double x = 100.0 + (double)j;
            rect_at(g, x, 0, 2, 90, 5, 1, 1, 1, -1.0 - (double)j, cur_w, cur_h);
            g[6] = 1.0; g[7] = 3.0; g[11] = 0.0; g[15] = 1.0;
            g[16] = x; g[18] = x + 2.0; g[22] = -1.0; g[54] = 90.0; g[55] = 45.0;
          }
          float *g7 = a + 7 * MB_INST;
          rect_at(g7, 100.0, 0, 2, 90, 5, 1, 1, 1, -7.0, cur_w, cur_h);
          g7[6] = 1.0; g7[7] = 3.0; g7[11] = 0.0; g7[15] = 1.0;
          g7[16] = 100.0; g7[18] = 102.0; g7[22] = -1.0; g7[54] = 90.0; g7[55] = 45.0;
          glass_forget(); canvas_lost();
          gl_present(a, 8, 1.0, 1.0, 1.0);
          int bc0 = blurs_made;
          gl_present(a, 8, 1.0, 1.0, 1.0);
          CHECK(blurs_made - bc0 == 0);
          c[8] = 0.0; c[10] = 1.0;
          int bc1 = blurs_made;
          gl_present(a, 8, 1.0, 1.0, 1.0);
          CHECK(blurs_made - bc1 >= 2);
          unsigned char *warm = pixels_of_fb(test_fb);
          glass_forget(); canvas_lost();
          gl_present(a, 8, 1.0, 1.0, 1.0);
          unsigned char *cold = pixels_of_fb(test_fb);
          CHECK(memcmp(warm, cold, (size_t)fb_w * (size_t)fb_h * 4u) == 0);
          free(warm); free(cold);
        }

        // Safety H: offscreen MB_LAYER_TEX under glass caches on static frames, ignores unrelated layers,
        // and selectively invalidates only glass referencing the updated layer (both glasses inside 150pt viewport,
        // separated by 76pt > blur capture margin)
        {
          cur_scale = 2.0; cur_w = (double)fb_w / 2.0; cur_h = (double)fb_h / 2.0;
          float l0[MB_INST];
          rect_at(l0, 0, 0, 30, 40, 0, 1, 0, 0, 0, 30.0, 40.0);
          CHECK(gl_layer_render(99, 60, 80, 2.0, l0, 1) == 1);
          float l_unrel[MB_INST];
          rect_at(l_unrel, 0, 0, 4, 4, 0, 0, 1, 0, 0, 4.0, 4.0);
          CHECK(gl_layer_render(100, 8, 8, 2.0, l_unrel, 1) == 1);
          float a[3 * MB_INST];
          rect_at(a, 4, 10, 30, 40, 4, 1, 1, 1, (double)(MB_LAYER_TEX + 99), cur_w, cur_h);
          a[12] = 0.0; a[13] = 0.0; a[14] = 1.0; a[15] = 1.0;
          float *g1 = a + MB_INST;
          rect_at(g1, 8, 14, 22, 32, 5, 1, 1, 1, -1.0, cur_w, cur_h);
          g1[6] = 1.0; g1[7] = 1.0; g1[11] = 0.2; g1[15] = 1.0;
          g1[16] = 0.0; g1[18] = 44.0;
          float *g2 = a + 2 * MB_INST;
          rect_at(g2, 110, 14, 30, 32, 5, 1, 1, 1, -2.0, cur_w, cur_h);
          g2[6] = 1.0; g2[7] = 1.0; g2[11] = 0.2; g2[15] = 1.0;
          g2[16] = 100.0; g2[18] = cur_w;
          glass_forget(); canvas_ok = 0;
          int bc_cold = blurs_made;
          gl_present(a, 3, 1.0, 1.0, 1.0);
          CHECK(blurs_made - bc_cold == 2);
          int bc0 = blurs_made;
          gl_present(a, 3, 1.0, 1.0, 1.0);
          CHECK(blurs_made - bc0 == 0);
          // Unrelated layer update must not invalidate either glass slot (0 re-blurs)
          l_unrel[8] = 1.0;
          CHECK(gl_layer_render(100, 8, 8, 2.0, l_unrel, 1) == 1);
          int bc_unrel = blurs_made;
          gl_present(a, 3, 1.0, 1.0, 1.0);
          CHECK(blurs_made - bc_unrel == 0);
          // Relevant layer update invalidates only g1 (1 re-blur, visible g2 remains cached)
          l0[8] = 0.0; l0[10] = 1.0;
          CHECK(gl_layer_render(99, 60, 80, 2.0, l0, 1) == 1);
          int bc1 = blurs_made;
          gl_present(a, 3, 1.0, 1.0, 1.0);
          CHECK(blurs_made - bc1 == 1);
          // Unrelated layer destroy must not invalidate either glass slot (0 re-blurs)
          gl_layer_destroy(100);
          int bc_unrel2 = blurs_made;
          gl_present(a, 3, 1.0, 1.0, 1.0);
          CHECK(blurs_made - bc_unrel2 == 0);
          gl_layer_destroy(99);
        }

        cur_w = saved_w; cur_h = saved_h; cur_scale = saved_sc;
        CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
        if (failed == f0) {
          printf("gles_render: cross_pane_glass_isolation ok (scales=1x/2x/2.75x + unclipped/rounded/subpixel/lens/bare-text/chain safety)\n");
        }
      }

      // Group-alpha zero-blur passthrough (kind == 14/15, slot 6 = 1.0, slot 7 = 0.0):
      // overlapping opaque red + blue inside alpha=0.5 layer over white must yield zero red bleed
      // (R=128, G=128, B=255), and nested layers multiply cleanly (0.5 * 0.5 = 0.25 green over white).
      {
        int f0 = failed;
        double saved_w = cur_w, saved_h = cur_h, saved_sc = cur_scale;
        cur_scale = 2.0; cur_w = (double)fb_w / 2.0; cur_h = (double)fb_h / 2.0;
        float a[10 * MB_INST];
        int n = 0;
        rect_at(a + n * MB_INST, 10, 10, 80, 40, 14, 1, 1, 1, 0, cur_w, cur_h);
        a[n * MB_INST + 6] = 1.0; a[n * MB_INST + 7] = 0.0; n++;
        rect_at(a + n * MB_INST, 10, 10, 60, 40, 0, 1, 0, 0, 0, cur_w, cur_h); n++;
        rect_at(a + n * MB_INST, 30, 10, 60, 40, 0, 0, 0, 1, 0, cur_w, cur_h); n++;
        rect_at(a + n * MB_INST, 10, 10, 80, 40, 15, 1, 1, 1, 0, cur_w, cur_h);
        a[n * MB_INST + 6] = 1.0; a[n * MB_INST + 7] = 0.0; a[n * MB_INST + 11] = 0.5; n++;
        rect_at(a + n * MB_INST, 100, 10, 40, 40, 14, 1, 1, 1, 0, cur_w, cur_h);
        a[n * MB_INST + 6] = 1.0; a[n * MB_INST + 7] = 0.0; n++;
        rect_at(a + n * MB_INST, 100, 10, 40, 40, 14, 1, 1, 1, 0, cur_w, cur_h);
        a[n * MB_INST + 6] = 1.0; a[n * MB_INST + 7] = 0.0; n++;
        rect_at(a + n * MB_INST, 100, 10, 40, 40, 0, 0, 1, 0, 0, cur_w, cur_h); n++;
        rect_at(a + n * MB_INST, 100, 10, 40, 40, 15, 1, 1, 1, 0, cur_w, cur_h);
        a[n * MB_INST + 6] = 1.0; a[n * MB_INST + 7] = 0.0; a[n * MB_INST + 11] = 0.5; n++;
        rect_at(a + n * MB_INST, 100, 10, 40, 40, 15, 1, 1, 1, 0, cur_w, cur_h);
        a[n * MB_INST + 6] = 1.0; a[n * MB_INST + 7] = 0.0; a[n * MB_INST + 11] = 0.5; n++;
        glass_forget(); canvas_ok = 0;
        gl_present(a, n, 1.0, 1.0, 1.0);
        unsigned char *px = pixels_of_fb(target_fb);
        // GL RGBA bottom-up: row = fb_h - 1 - py (y=30pt -> py=60)
        int row = fb_h - 1 - 60;
        unsigned char *p_red = px + ((size_t)row * (size_t)fb_w + 40) * 4;
        unsigned char *p_ovl = px + ((size_t)row * (size_t)fb_w + 100) * 4;
        unsigned char *p_blu = px + ((size_t)row * (size_t)fb_w + 160) * 4;
        unsigned char *p_out = px + ((size_t)row * (size_t)fb_w + 10) * 4;
        unsigned char *p_nst = px + ((size_t)row * (size_t)fb_w + 240) * 4;
        CHECK(abs((int)p_red[0] - 255) <= 2 && abs((int)p_red[1] - 128) <= 2 && abs((int)p_red[2] - 128) <= 2);
        CHECK(abs((int)p_ovl[0] - 128) <= 2 && abs((int)p_ovl[1] - 128) <= 2 && abs((int)p_ovl[2] - 255) <= 2);
        CHECK(abs((int)p_blu[0] - 128) <= 2 && abs((int)p_blu[1] - 128) <= 2 && abs((int)p_blu[2] - 255) <= 2);
        CHECK(p_out[0] == 255 && p_out[1] == 255 && p_out[2] == 255);
        CHECK(abs((int)p_nst[0] - 191) <= 3 && abs((int)p_nst[1] - 255) <= 2 && abs((int)p_nst[2] - 191) <= 3);
        free(px);
        cur_w = saved_w; cur_h = saved_h; cur_scale = saved_sc;
        CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
        if (failed == f0) {
          printf("gles_render: group_alpha_passthrough ok\n");
        }
      }

      // Wave 5B: (a) parallel 32-lane dark AD_PEAK_FS (zero alloc in light mode, lifts off-grid patch in dark mode);
      // (b) cached-backdrop A->B->C->A cap_gen convergence + O(N) region_untouched_in_range + exact dirty union area;
      // (c) leading clear-color full-screen rect elision (bit-exact opaque + non-elision when over_other=1).
      {
        int f0 = failed;
        double saved_w = cur_w, saved_h = cur_h, saved_sc = cur_scale;
        int saved_over = over_other;
        cur_scale = 2.0; cur_w = (double)fb_w / 2.0; cur_h = (double)fb_h / 2.0;

        // (a) Light-mode adaptive glass must NOT allocate ad_peak_tex
        glass_free();
        CHECK(ad_peak_tex == 0);
        {
          float a[3 * MB_INST];
          rect_at(a + 0 * MB_INST, 0, 0, cur_w, cur_h, 0, 0.96, 0.95, 0.94, 0, cur_w, cur_h);
          rect_at(a + 1 * MB_INST, 20, 20, 120, 44, 6, 1.0, 1.0, 1.0, -1, cur_w, cur_h);
          a[1 * MB_INST + 4] = 22.0; a[1 * MB_INST + 6] = 1.0; a[1 * MB_INST + 7] = 2.0;
          a[1 * MB_INST + 11] = 0.404; a[1 * MB_INST + 14] = -1.0; a[1 * MB_INST + 15] = 1.0;
          a[1 * MB_INST + 21] = 6.0;
          gl_set_fixed_dt(1.0 / 60.0);
          gl_present(a, 2, 0.96, 0.95, 0.94);
          CHECK(ad_peak_tex == 0);
        }

        // (a2) Dark-mode wide capsule (w=280pt -> hx=140, 2*nx+1=35 > 32 lanes) with 10x10 off-grid white patch
        // across 5 y-phases: verifies ad_peak_tex allocation, 32-lane reduction accuracy (min_luma >= 235),
        // and non-lifting baseline without white patch (<= 190).
        {
          double prev_w = cur_w, prev_h = cur_h, prev_sc = cur_scale;
          cur_scale = 1.0; cur_w = (double)fb_w; cur_h = (double)fb_h;
          gl_set_fixed_dt(1.0 / 60.0);
          // Baseline without white patch: gray ink (0.68) over pure dark backdrop must NOT lift
          {
            glass_free();
            gl_adaptive_reset();
            float sc[3 * MB_INST];
            rect_at(sc + 0 * MB_INST, 0, 0, cur_w, cur_h, 0, 0.01, 0.01, 0.01, 0, cur_w, cur_h);
            rect_at(sc + 1 * MB_INST, 10.0, 40.0, 280.0, 40.0, 6, 0.125, 0.125, 0.125, -1, cur_w, cur_h);
            sc[1 * MB_INST + 4] = 20.0; sc[1 * MB_INST + 6] = 1.0; sc[1 * MB_INST + 7] = 2.0;
            sc[1 * MB_INST + 11] = 0.404; sc[1 * MB_INST + 14] = -1.0; sc[1 * MB_INST + 15] = 1.0;
            sc[1 * MB_INST + 21] = 6.0;
            rect_at(sc + 2 * MB_INST, 250.0, 52.0, 16.0, 16.0, 10, 0.68, 0.68, 0.68, 0, cur_w, cur_h);
            sc[2 * MB_INST + 4] = 4.0;
            sc[2 * MB_INST + 12] = 0.0; sc[2 * MB_INST + 13] = 0.5;
            sc[2 * MB_INST + 14] = 1.0; sc[2 * MB_INST + 15] = 0.5;
            sc[2 * MB_INST + 21] = 150.0; sc[2 * MB_INST + 22] = 60.0; sc[2 * MB_INST + 23] = 280.0;
            gl_present(sc, 3, 0.01, 0.01, 0.01);
            CHECK(ad_peak_tex != 0);
            unsigned char *px = pixels_of_fb(target_fb);
            size_t idx = ((size_t)(fb_h - 1 - 60) * (size_t)fb_w + 258u) * 4u;
            int lum = (px[idx + 0] * 2126 + px[idx + 1] * 7152 + px[idx + 2] * 722) / 10000;
            CHECK(lum <= 190);
            free(px);
          }
          // 5 y-phases with 10x10 off-grid white patch at x=64..74 (between coarse 3x5 probes 43.6 and 96.8)
          double ys[5] = {46.0, 50.0, 55.0, 60.0, 64.0};
          int min_luma = 255;
          for (int i = 0; i < 5; i++) {
            glass_free();
            gl_adaptive_reset();
            float sc[4 * MB_INST];
            rect_at(sc + 0 * MB_INST, 0, 0, cur_w, cur_h, 0, 0.01, 0.01, 0.01, 0, cur_w, cur_h);
            rect_at(sc + 1 * MB_INST, 64.0, ys[i], 10.0, 10.0, 0, 1.0, 1.0, 1.0, 0, cur_w, cur_h);
            rect_at(sc + 2 * MB_INST, 10.0, 40.0, 280.0, 40.0, 6, 0.125, 0.125, 0.125, -1, cur_w, cur_h);
            sc[2 * MB_INST + 4] = 20.0; sc[2 * MB_INST + 6] = 1.0; sc[2 * MB_INST + 7] = 2.0;
            sc[2 * MB_INST + 11] = 0.404; sc[2 * MB_INST + 14] = -1.0; sc[2 * MB_INST + 15] = 1.0;
            sc[2 * MB_INST + 21] = 6.0;
            rect_at(sc + 3 * MB_INST, 250.0, 52.0, 16.0, 16.0, 10, 0.68, 0.68, 0.68, 0, cur_w, cur_h);
            sc[3 * MB_INST + 4] = 4.0;
            sc[3 * MB_INST + 12] = 0.0; sc[3 * MB_INST + 13] = 0.5;
            sc[3 * MB_INST + 14] = 1.0; sc[3 * MB_INST + 15] = 0.5;
            sc[3 * MB_INST + 21] = 150.0; sc[3 * MB_INST + 22] = 60.0; sc[3 * MB_INST + 23] = 280.0;
            gl_present(sc, 4, 0.01, 0.01, 0.01);
            CHECK(ad_peak_tex != 0);
            unsigned char *px = pixels_of_fb(target_fb);
            size_t idx = ((size_t)(fb_h - 1 - 60) * (size_t)fb_w + 258u) * 4u;
            int lum = (px[idx + 0] * 2126 + px[idx + 1] * 7152 + px[idx + 2] * 722) / 10000;
            if (lum < min_luma) min_luma = lum;
            free(px);
          }
          CHECK(min_luma >= 235);
          printf("gles_render: dark wide-capsule parallel peak min_luma=%d (>=235)\n", min_luma);
          cur_w = prev_w; cur_h = prev_h; cur_scale = prev_sc;
        }

        // (b) Exact dirty union area (overlapping rects must NOT double-count) + >=65% onscreen canvas_fb bypass
        {
          double ov[2][4] = {{0.0, 0.0, 60.0, 100.0}, {2.0, 0.0, 60.0, 100.0}};
          double ua = gl_dirty_union_area(ov, 2, 100.0, 100.0);
          CHECK(fabs(ua - 6200.0) < 1e-6);
          double ov2[2][4] = {{0.0, 0.0, 40.0, 100.0}, {30.0, 0.0, 40.0, 100.0}};
          double ua2 = gl_dirty_union_area(ov2, 2, 100.0, 100.0);
          CHECK(fabs(ua2 - 7000.0) < 1e-6);
          float r1[MB_INST];
          rect_at(r1, 10, 10, 40, 40, 0, 0.2, 0.4, 0.8, 0, cur_w, cur_h);
          int saved_off = offscreen;
          offscreen = 0;
          // 50% dirty area uses canvas_fb (canvas_ok == 1)
          gl_dirty_add(0, 0, cur_w, cur_h * 0.50);
          gl_present(r1, 1, 1.0, 1.0, 1.0);
          CHECK(canvas_ok == 1);
          // 80% dirty area (>=65%) promotes to dirty_whole and draws directly to target_fb (canvas_ok == 0)
          gl_dirty_add(0, 0, cur_w, cur_h * 0.80);
          gl_present(r1, 1, 1.0, 1.0, 1.0);
          CHECK(canvas_ok == 0);
          offscreen = saved_off;
        }

        // (c) O(N) region_untouched_in_range with 4096 negative-tid instances
        {
          const int N_LONG = 4096;
          float *lf = (float *)calloc((size_t)(N_LONG + 1) * MB_INST, sizeof(float));
          CHECK(lf != NULL);
          for (int i = 0; i < N_LONG; i++) {
            float *b = lf + (size_t)i * MB_INST;
            b[0] = 0.0f; b[1] = 0.0f; b[2] = 20.0f; b[3] = 20.0f; b[5] = 6.0f;
            b[16] = 0.0f; b[17] = 0.0f; b[18] = 400.0f; b[19] = 400.0f; b[20] = -1.0f;
          }
          float box[4] = {150.0f, 150.0f, 250.0f, 200.0f};
          CHECK(region_untouched_in_range(lf, 0, N_LONG, N_LONG, box) == 1);
          float *hit = lf + (size_t)N_LONG * MB_INST;
          hit[0] = 160.0f; hit[1] = 160.0f; hit[2] = 20.0f; hit[3] = 20.0f; hit[5] = 6.0f;
          hit[16] = 0.0f; hit[17] = 0.0f; hit[18] = 400.0f; hit[19] = 400.0f; hit[20] = -1.0f;
          CHECK(region_untouched_in_range(lf, 0, N_LONG + 1, N_LONG + 1, box) == 0);
          free(lf);
        }

        // (d) Cached-backdrop A->B->C->A cap_gen convergence on GLES3
        {
          glass_free();
          gl_adaptive_reset();
          gl_set_fixed_dt(1.0 / 60.0);
          float sc[3 * MB_INST];
          double bg_vals[4] = {0.98, 0.02, 0.50, 0.98};
          unsigned char *px_a0 = NULL;
          for (int ph = 0; ph < 4; ph++) {
            double v = bg_vals[ph];
            rect_at(sc + 0 * MB_INST, 0, 0, cur_w, cur_h, 0, v, v, v, 0, cur_w, cur_h);
            rect_at(sc + 1 * MB_INST, 20, 20, 120, 44, 6, 1.0, 1.0, 1.0, -1, cur_w, cur_h);
            sc[1 * MB_INST + 4] = 22.0; sc[1 * MB_INST + 6] = 1.0; sc[1 * MB_INST + 7] = 2.0;
            sc[1 * MB_INST + 11] = 0.404; sc[1 * MB_INST + 14] = -1.0; sc[1 * MB_INST + 15] = 1.0;
            sc[1 * MB_INST + 21] = 6.0;
            int b0 = blurs_made;
            gl_present(sc, 2, 1.0, 1.0, 1.0);
            if (ph == 3) {
              // Returning to A hits cached glass slot (0 re-blurs) yet MUST trigger settling via cap_gen!
              CHECK(blurs_made == b0);
              CHECK(gl_adaptive_settling() == 1);
            }
            for (int st = 0; st < 40 && gl_adaptive_settling(); st++) {
              glFinish();
              gl_adaptive_step();
            }
            CHECK(gl_adaptive_settling() == 0);
            if (ph == 0) px_a0 = pixels_of_fb(target_fb);
            if (ph == 3) {
              unsigned char *px_a1 = pixels_of_fb(target_fb);
              CHECK(memcmp(px_a0, px_a1, (size_t)fb_w * (size_t)fb_h * 4u) == 0);
              free(px_a1);
            }
          }
          free(px_a0);
        }

        // (d2) Settling begun by a capture made again ends by value: where the slot's state eases to is where it is (a
        // spinner in the capture but far from the slot), its read back taken at once ends it within two steps; where
        // it is not (a strip under the slot), it eases as before; a read back that comes late keeps it easing, never
        // waited for, and ends it as it comes.
        {
          glass_free();
          gl_adaptive_reset();
          gl_set_fixed_dt(1.0 / 60.0);
          float sc[4 * MB_INST];
          rect_at(sc + 0 * MB_INST, 0, 0, cur_w, cur_h, 0, 0.90, 0.90, 0.90, 0, cur_w, cur_h);
          rect_at(sc + 1 * MB_INST, 70, 40, 10, 10, 0, 0.10, 0.10, 0.10, 0, cur_w, cur_h);
          rect_at(sc + 2 * MB_INST, 104, 32, 112, 36, 0, 0.85, 0.85, 0.85, 0, cur_w, cur_h);
          rect_at(sc + 3 * MB_INST, 100, 30, 120, 40, 6, 1.0, 1.0, 1.0, -1, cur_w, cur_h);
          sc[3 * MB_INST + 4] = 20.0; sc[3 * MB_INST + 6] = 1.0; sc[3 * MB_INST + 7] = 2.0;
          sc[3 * MB_INST + 11] = 0.404; sc[3 * MB_INST + 14] = -1.0; sc[3 * MB_INST + 15] = 1.0;
          sc[3 * MB_INST + 21] = 40.0;  // (its capture grown 42 pt: the spinner 20 pt left of it is in it)
          int steps[4] = {0, 0, 0, 0}, blurred[4] = {0, 0, 0, 0};
          unsigned char *px_late = NULL, *px_first = NULL;
          for (int ph = 0; ph < 5; ph++) {
            // (the last: rest 60 ms first, then the spinner turns again, its read backs taken 6 polls late)
            if (ph == 4) {
              for (int q = 0; q < 4; q++) gl_present(sc, 4, 0.9, 0.9, 0.9);
              ad_rb_poll_late = 6;
            }
            if (ph == 1 || ph == 3 || ph == 4) {
              float v = ph == 1 ? 0.7f : ph == 3 ? 0.1f : 0.5f;
              sc[1 * MB_INST + 8] = sc[1 * MB_INST + 9] = sc[1 * MB_INST + 10] = v;
            }
            if (ph == 2) sc[2 * MB_INST + 8] = sc[2 * MB_INST + 9] = sc[2 * MB_INST + 10] = 0.1f;
            int b0 = blurs_made;
            gl_present(sc, 4, 0.9, 0.9, 0.9);
            if (ph > 0) blurred[ph - 1] = blurs_made - b0;
            if (ph == 4) px_first = pixels_of_fb(target_fb);
            int n = 0;
            for (; n < 60 && gl_adaptive_settling(); n++) {
              glFinish();
              gl_adaptive_step();
            }
            if (ph > 0) steps[ph - 1] = n;
            CHECK(gl_adaptive_settling() == 0);
            if (ph == 4) px_late = pixels_of_fb(target_fb);
          }
          CHECK(ad_rb_poll_late == 0);
          CHECK(blurred[0] == 1 && blurred[1] == 1 && blurred[2] == 1 && blurred[3] == 1);
          // spinner: at most two steps; strip: eased past them; the spinner after it (its state, settled by time, still a
          // step from where the strip took it): eased till its read back says it no longer moves, sooner than by time;
          // read late: no sooner than it came
          CHECK(steps[0] <= 2);
          CHECK(steps[1] > 2);
          CHECK(steps[2] < steps[1]);
          CHECK(steps[3] > steps[0] && steps[3] <= 5);
          // (its steps while the read back was late eased it nowhere: the frame they end on is the one it began on)
          CHECK(px_first && px_late && memcmp(px_first, px_late, (size_t)fb_w * (size_t)fb_h * 4u) == 0);
          free(px_first);
          free(px_late);
          // continuous animation (spinner changes every frame for 20 frames at 60 Hz, GPU finished each frame so the
          // first readback ends settling before frame 2): only the first change after a 60 ms rest starts a readback
          for (int q = 0; q < 4; q++) gl_present(sc, 4, 0.9, 0.9, 0.9);
          glFinish();
          int cont_f0 = fences_made;
          for (int f = 0; f < 20; f++) {
            float v = 0.1f + 0.04f * (float)(f % 10);
            sc[1 * MB_INST + 8] = sc[1 * MB_INST + 9] = sc[1 * MB_INST + 10] = v;
            gl_present(sc, 4, 0.9, 0.9, 0.9);
            glFinish();
          }
          int cont_fences = fences_made - cont_f0;
          CHECK(cont_fences == 1);
          printf("gles_render: ad_settle_by_value: spinner %d steps, strip %d, spinner back %d, read 6 late %d, cont20 fences %d (blurred %d %d %d %d)\n",
                 steps[0], steps[1], steps[2], steps[3], cont_fences, blurred[0], blurred[1], blurred[2], blurred[3]);
        }

        // (d3) Non-blocking zero-draw poll (gl_poll_adaptive_settling) + surface_run preservation:
        //   1) Spinner in capture margin triggers cap_changed + ad_rb_at_change -> gl_adaptive_settling()==1,
        //      whole frame still records SURFACE_HIST_FULL; gl_poll_adaptive_settling() clears settling to 0
        //      without drawing or swapping, leaving surface_run intact so the next local change hits surface_part.
        //   2) Real backdrop luminance change under glass: gl_poll_adaptive_settling() returns 1 and normal
        //      60Hz settling runs until convergence.
        //   3) Late fence (ad_rb_poll_late > 0): gl_poll_adaptive_settling() returns 1 non-blockingly until
        //      the fence completes, then returns 0 with zero draws.
        {
          int saved_off = offscreen, saved_pw = gl_parts_whole, saved_age = test_age;
          offscreen = 0;
          gl_parts_whole = 1;
          test_age = 1;
          surface_forget();
          glass_free();
          gl_adaptive_reset();
          gl_set_fixed_dt(1.0 / 60.0);
          float sc[5 * MB_INST];
          rect_at(sc + 0 * MB_INST, 0, 0, cur_w, cur_h, 0, 0.90, 0.90, 0.90, 0, cur_w, cur_h);
          rect_at(sc + 1 * MB_INST, 70, 40, 10, 10, 0, 0.10, 0.10, 0.10, 0, cur_w, cur_h);
          rect_at(sc + 2 * MB_INST, 104, 32, 112, 36, 0, 0.85, 0.85, 0.85, 0, cur_w, cur_h);
          rect_at(sc + 3 * MB_INST, 100, 30, 120, 40, 6, 1.0, 1.0, 1.0, -1, cur_w, cur_h);
          sc[3 * MB_INST + 4] = 20.0; sc[3 * MB_INST + 6] = 1.0; sc[3 * MB_INST + 7] = 2.0;
          sc[3 * MB_INST + 11] = 0.404; sc[3 * MB_INST + 14] = -1.0; sc[3 * MB_INST + 15] = 1.0;
          sc[3 * MB_INST + 21] = 40.0;
          rect_at(sc + 4 * MB_INST, 10, 10, 8, 8, 0, 0.20, 0.40, 0.80, 0, cur_w, cur_h);
          size_t need_f = gl_frame_floats(5);
          if (fcap < need_f) {
            fcap = need_f * 2;
            fbuf = (float *)realloc(fbuf, fcap * sizeof(float));
          }
          // Cold frame + 4 quiet frames (>= 60 ms rest)
          for (int q = 0; q < 5; q++) {
            int32_t cnt = mb_groups_floats(fbuf, sc, 5);
            flip_layer_uvs(fbuf, cnt);
            gl_present_surface(cnt, 0.9, 0.9, 0.9, query_age, spy_set_damage);
            surface_swapped();
          }
          CHECK(gl_adaptive_settling() == 0);
          // 1) Spinner changes in capture margin -> cap_changed + ad_rb_at_change -> settling=1, SURFACE_HIST_FULL kept
          sc[1 * MB_INST + 8] = sc[1 * MB_INST + 9] = sc[1 * MB_INST + 10] = 0.70f;
          gl_dirty_add(70, 40, 10, 10);
          {
            int32_t cnt = mb_groups_floats(fbuf, sc, 5);
            flip_layer_uvs(fbuf, cnt);
            gl_present_surface(cnt, 0.9, 0.9, 0.9, query_age, spy_set_damage);
            surface_swapped();
          }
          CHECK(gl_adaptive_settling() == 1);
          CHECK(surface_run.shown == 1);
          // Zero-draw poll after GPU completes clears settling and keeps surface_run intact
          glFinish();
          int poll_unchanged = gl_poll_adaptive_settling();
          CHECK(poll_unchanged == 0);
          CHECK(gl_adaptive_settling() == 0);
          CHECK(surface_run.shown == 1);
          // Next frame with local change outside glass hits partial update immediately
          sc[4 * MB_INST + 8] = 0.80f;
          gl_dirty_add(10, 10, 8, 8);
          age_target_ops = 0;
          dmg_q0 = age_queries;
          dmg_calls = dmg_bad = dmg_n = 0;
          {
            int32_t cnt = mb_groups_floats(fbuf, sc, 5);
            flip_layer_uvs(fbuf, cnt);
            gl_present_surface(cnt, 0.9, 0.9, 0.9, query_age, spy_set_damage);
            surface_swapped();
          }
          CHECK(dmg_calls == 1 && !dmg_bad && dmg_n >= 1);
          CHECK(gl_adaptive_settling() == 0);

          // 2) Late fence (ad_rb_poll_late > 0): non-blocking poll returns 1 while pending, then 0 when ready
          for (int q = 0; q < 4; q++) {
            int32_t cnt = mb_groups_floats(fbuf, sc, 5);
            flip_layer_uvs(fbuf, cnt);
            gl_present_surface(cnt, 0.9, 0.9, 0.9, query_age, spy_set_damage);
            surface_swapped();
          }
          sc[1 * MB_INST + 8] = sc[1 * MB_INST + 9] = sc[1 * MB_INST + 10] = 0.50f;
          {
            int32_t cnt = mb_groups_floats(fbuf, sc, 5);
            flip_layer_uvs(fbuf, cnt);
            gl_present_surface(cnt, 0.9, 0.9, 0.9, query_age, spy_set_damage);
            surface_swapped();
          }
          CHECK(gl_adaptive_settling() == 1);
          glFinish();
          ad_rb_poll_late = 3;
          for (int p = 0; p < 3; p++) CHECK(gl_poll_adaptive_settling() == 1);
          CHECK(gl_poll_adaptive_settling() == 0);
          CHECK(ad_rb_poll_late == 0 && gl_adaptive_settling() == 0);

          // 3) Reverse test: real backdrop luminance change under glass -> poll MUST return 1
          for (int q = 0; q < 4; q++) {
            int32_t cnt = mb_groups_floats(fbuf, sc, 5);
            flip_layer_uvs(fbuf, cnt);
            gl_present_surface(cnt, 0.9, 0.9, 0.9, query_age, spy_set_damage);
            surface_swapped();
          }
          sc[2 * MB_INST + 8] = sc[2 * MB_INST + 9] = sc[2 * MB_INST + 10] = 0.10f;
          {
            int32_t cnt = mb_groups_floats(fbuf, sc, 5);
            flip_layer_uvs(fbuf, cnt);
            gl_present_surface(cnt, 0.9, 0.9, 0.9, query_age, spy_set_damage);
            surface_swapped();
          }
          CHECK(gl_adaptive_settling() == 1);
          glFinish();
          int poll_changed = gl_poll_adaptive_settling();
          CHECK(poll_changed == 1 && gl_adaptive_settling() == 1);
          int ease_steps = 0;
          for (; ease_steps < 60 && gl_adaptive_settling(); ease_steps++) {
            glFinish();
            gl_adaptive_step();
          }
          CHECK(ease_steps > 2 && gl_adaptive_settling() == 0);
          printf("gles_render: ad_poll_no_redraw ok (unchanged=%d partial_dmg=%d changed=%d ease=%d late3=0)\n",
                 poll_unchanged, dmg_calls, poll_changed, ease_steps);

          surface_forget();
          glass_free();
          gl_adaptive_reset();
          offscreen = saved_off;
          gl_parts_whole = saved_pw;
          test_age = saved_age;
        }

        // (e) Leading clear-color full-screen rect elision:
        // Compare 3 elided full-viewport clear rects against 2 NON-elided half-viewport clear rects actually
        // rasterized by prog_rect (proves glClear == shader-rasterized clear rect byte-for-byte), plus over_other=1.
        {
          double cr = 0.9607843137, cg = 0.9529411765, cb = 0.9372549020;
          float with3[4 * MB_INST], drawn2[3 * MB_INST];
          for (int k = 0; k < 3; k++) {
            rect_at(with3 + k * MB_INST, 0, 0, cur_w, cur_h, 0, cr, cg, cb, 0, cur_w, cur_h);
            with3[k * MB_INST + 11] = 1.0;
          }
          rect_at(with3 + 3 * MB_INST, 30, 30, 50, 40, 0, 0.2, 0.4, 0.8, 0, cur_w, cur_h);
          // Two half-screen rects cover [0, cur_w) x [0, cur_h) without triggering full-viewport elision
          rect_at(drawn2 + 0 * MB_INST, 0, 0, cur_w * 0.5, cur_h, 0, cr, cg, cb, 0, cur_w, cur_h);
          drawn2[0 * MB_INST + 11] = 1.0;
          rect_at(drawn2 + 1 * MB_INST, cur_w * 0.5, 0, cur_w * 0.5, cur_h, 0, cr, cg, cb, 0, cur_w, cur_h);
          drawn2[1 * MB_INST + 11] = 1.0;
          memcpy(drawn2 + 2 * MB_INST, with3 + 3 * MB_INST, MB_INST * sizeof(float));
          over_other = 0;
          canvas_ok = 0;
          gl_present(with3, 4, cr, cg, cb);
          unsigned char *p3 = pixels_of_fb(target_fb);
          canvas_ok = 0;
          gl_present(drawn2, 3, cr, cg, cb);
          unsigned char *pd = pixels_of_fb(target_fb);
          CHECK(memcmp(p3, pd, (size_t)fb_w * (size_t)fb_h * 4u) == 0);
          free(p3); free(pd);
          // over_other=1 clears target to (0,0,0,0), so full-screen rect matching (cr,cg,cb) MUST NOT be elided
          over_other = 1;
          canvas_ok = 0;
          gl_present(with3, 4, cr, cg, cb);
          unsigned char *po = pixels_of_fb(target_fb);
          CHECK(po[3] == 255 && abs((int)po[0] - 245) <= 1 && abs((int)po[1] - 243) <= 1 && abs((int)po[2] - 239) <= 1);
          free(po);
        }

        over_other = saved_over;
        cur_w = saved_w; cur_h = saved_h; cur_scale = saved_sc;
        gl_set_fixed_dt(0.0);
        CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
        if (failed == f0) {
          printf("gles_render: wave5b_dark_peak_gles_parity_clear_elision ok\n");
        }
      }

      // Whole-aperture medial-spine convex-dome liquid refraction (kind == 6, bezel < 0) parity on GLES3:
      // (a) circle straddling blue/red boundary at x=110 pulls red inward to x=105 (bezel=-24) vs outward blue at x=114 (bezel=+24);
      // (b) 180x140 r=16 non-capsule rect over red->blue gradient bands has zero diagonal X-seam across x-x0 == y-y0;
      // (c) 130x36 r=18 wide capsule has zero midline V-kink on horizontal edge and zero barrel bow on vertical edge.
      {
        int f0 = failed;
        double saved_w = cur_w, saved_h = cur_h, saved_sc = cur_scale;
        cur_scale = 2.0; cur_w = (double)fb_w / 2.0; cur_h = (double)fb_h / 2.0;
        for (int mode = 0; mode < 2; mode++) {
          float a[3 * MB_INST];
          rect_at(a + 0 * MB_INST, 0, 0, 110, cur_h, 0, 0.0f, 0.2f, 1.0f, 0, cur_w, cur_h);
          rect_at(a + 1 * MB_INST, 110, 0, cur_w - 110, cur_h, 0, 1.0f, 0.1f, 0.1f, 0, cur_w, cur_h);
          rect_at(a + 2 * MB_INST, 40, 40, 80, 80, 6, 1.0f, 1.0f, 1.0f, -1, cur_w, cur_h);
          a[2 * MB_INST + 4] = 40.0f;
          a[2 * MB_INST + 6] = 1.0f;
          a[2 * MB_INST + 7] = 0.0f;
          a[2 * MB_INST + 11] = 48.0f / 255.0f;
          a[2 * MB_INST + 12] = 0.5f;
          a[2 * MB_INST + 13] = (mode == 0) ? -24.0f : 24.0f;
          a[2 * MB_INST + 14] = 0.0f;
          a[2 * MB_INST + 15] = 1.0f;
          a[2 * MB_INST + 21] = 20.0f;
          a[2 * MB_INST + 22] = 0.0f;
          a[2 * MB_INST + 23] = 0.0f;
          a[2 * MB_INST + 36] = 40.0f; a[2 * MB_INST + 37] = 40.0f;
          a[2 * MB_INST + 38] = 40.0f; a[2 * MB_INST + 39] = 40.0f;
          glass_forget(); canvas_ok = 0;
          gl_present(a, 3, 1.0, 1.0, 1.0);
          unsigned char *px = pixels_of_fb(target_fb);
          int row = fb_h - 1 - 160;
          unsigned char *p_left = px + ((size_t)row * (size_t)fb_w + 210u) * 4u;
          unsigned char *p_right = px + ((size_t)row * (size_t)fb_w + 228u) * 4u;
          if (mode == 0) {
            CHECK((int)p_left[0] > (int)p_left[2] + 50);
          } else {
            CHECK((int)p_right[2] > (int)p_right[0] + 50);
          }
          free(px);
        }
        // Non-capsule rounded rect (r=16) diagonal continuity check
        {
          float a[25 * MB_INST];
          int n = 0;
          for (int b = 0; b < 24; b++) {
            float t = (float)b / 23.0f;
            rect_at(a + n * MB_INST, (float)(b * 10), 0, 10, cur_h, 0, 1.0f - t, 0.2f, t, 0, cur_w, cur_h);
            n++;
          }
          rect_at(a + n * MB_INST, 10, 10, 180, 140, 6, 1.0f, 1.0f, 1.0f, -1, cur_w, cur_h);
          a[n * MB_INST + 4] = 16.0f;
          a[n * MB_INST + 6] = 1.0f;
          a[n * MB_INST + 7] = 0.0f;
          a[n * MB_INST + 11] = 48.0f / 255.0f;
          a[n * MB_INST + 12] = 0.5f;
          a[n * MB_INST + 13] = -24.0f;
          a[n * MB_INST + 14] = 0.0f;
          a[n * MB_INST + 15] = 1.0f;
          a[n * MB_INST + 21] = 20.0f;
          a[n * MB_INST + 22] = 0.0f;
          a[n * MB_INST + 23] = 0.0f;
          a[n * MB_INST + 36] = 16.0f; a[n * MB_INST + 37] = 16.0f;
          a[n * MB_INST + 38] = 16.0f; a[n * MB_INST + 39] = 16.0f;
          n++;
          glass_forget(); canvas_ok = 0;
          gl_present(a, n, 1.0, 1.0, 1.0);
          unsigned char *px = pixels_of_fb(target_fb);
          int max_diag = 0;
          for (int d = 24; d <= 60; d += 8) {
            int row1 = fb_h - 1 - (10 + d - 1) * 2;
            int row2 = fb_h - 1 - (10 + d + 1) * 2;
            unsigned char *p1 = px + ((size_t)row1 * (size_t)fb_w + (size_t)((10 + d + 1) * 2)) * 4u;
            unsigned char *p2 = px + ((size_t)row2 * (size_t)fb_w + (size_t)((10 + d - 1) * 2)) * 4u;
            for (int c = 0; c < 3; c++) {
              int df = abs((int)p1[c] - (int)p2[c]);
              if (df > max_diag) max_diag = df;
            }
          }
          CHECK(max_diag <= 16);
          free(px);
        }
        // Wide capsule (130x36, r=18, centered at x=75, y=58) inside existing 300x600 FB (cur_w=150, cur_h=300 @2x):
        // zero V-kink on horizontal boundary & zero barrel bow on vertical boundary along straight midsection.
        {
          for (int pass = 0; pass < 2; pass++) {
            float a[3 * MB_INST];
            if (pass == 0) {
              rect_at(a + 0 * MB_INST, 0, 0, cur_w, 46, 0, 1.0f, 0.0f, 0.0f, 0, cur_w, cur_h);
              rect_at(a + 1 * MB_INST, 0, 46, cur_w, cur_h - 46, 0, 0.0f, 0.0f, 1.0f, 0, cur_w, cur_h);
            } else {
              rect_at(a + 0 * MB_INST, 0, 0, 56, cur_h, 0, 1.0f, 0.0f, 0.0f, 0, cur_w, cur_h);
              rect_at(a + 1 * MB_INST, 56, 0, cur_w - 56, cur_h, 0, 0.0f, 0.0f, 1.0f, 0, cur_w, cur_h);
            }
            rect_at(a + 2 * MB_INST, 10, 40, 130, 36, 6, 1.0f, 1.0f, 1.0f, -1, cur_w, cur_h);
            a[2 * MB_INST + 4] = 18.0f;
            a[2 * MB_INST + 6] = 1.0f;
            a[2 * MB_INST + 7] = 0.0f;
            a[2 * MB_INST + 11] = 48.0f / 255.0f;
            a[2 * MB_INST + 12] = 0.5f;
            a[2 * MB_INST + 13] = -24.0f;
            a[2 * MB_INST + 14] = 0.0f;
            a[2 * MB_INST + 15] = 1.0f;
            a[2 * MB_INST + 21] = 14.0f;
            a[2 * MB_INST + 22] = 0.0f;
            a[2 * MB_INST + 23] = 0.0f;
            a[2 * MB_INST + 36] = 18.0f; a[2 * MB_INST + 37] = 18.0f;
            a[2 * MB_INST + 38] = 18.0f; a[2 * MB_INST + 39] = 18.0f;
            glass_forget(); canvas_ok = 0;
            gl_present(a, 3, 1.0, 1.0, 1.0);
            unsigned char *px = pixels_of_fb(target_fb);
            if (pass == 0) {
              int min_y = 9999, max_y = -1;
              int xs[5] = { 50, 73, 75, 77, 100 };
              for (int i = 0; i < 5; i++) {
                int xpx = xs[i] * 2;
                int edge_y = -1;
                for (int ypx = 82; ypx <= 150; ypx++) {
                  int row = fb_h - 1 - ypx;
                  unsigned char *p = px + ((size_t)row * (size_t)fb_w + (size_t)xpx) * 4u;
                  if (p[2] > p[0]) { edge_y = ypx; break; }
                }
                CHECK(edge_y >= 82);
                if (edge_y < min_y) min_y = edge_y;
                if (edge_y > max_y) max_y = edge_y;
              }
              CHECK(max_y - min_y <= 2);
            } else {
              int min_x = 9999, max_x = -1;
              int ys[5] = { 46, 52, 58, 64, 70 };
              for (int i = 0; i < 5; i++) {
                int ypx = ys[i] * 2;
                int row = fb_h - 1 - ypx;
                int edge_x = -1;
                for (int xpx = 80; xpx <= 145; xpx++) {
                  unsigned char *p = px + ((size_t)row * (size_t)fb_w + (size_t)xpx) * 4u;
                  if (p[2] > p[0]) { edge_x = xpx; break; }
                }
                CHECK(edge_x >= 80);
                if (edge_x < min_x) min_x = edge_x;
                if (edge_x > max_x) max_x = edge_x;
              }
              CHECK(max_x - min_x <= 2);
            }
            free(px);
          }
        }
        cur_w = saved_w; cur_h = saved_h; cur_scale = saved_sc;
        CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
        if (failed == f0) {
          printf("gles_render: convex_dome_minification_rect_and_capsule ok\n");
        }
      }

      // 24z) New 2D storage comes poisoned (tex_poison_2d), not zeroed as llvmpipe leaves it: a texel the renderer
      //      shows without writing or clearing it reads back loud, as uninitialized memory on a tiler would.
      {
        GLuint pt = 0, pf = 0;
        glGenTextures(1, &pt);
        glBindTexture(GL_TEXTURE_2D, pt);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 4, 4);
        glGenFramebuffers(1, &pf);
        glBindFramebuffer(GL_FRAMEBUFFER, pf);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, pt, 0);
        uint8_t poison_px[4] = {0, 0, 0, 0};
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(3, 3, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, poison_px);
        CHECK(poison_px[0] == 0xEE && poison_px[1] == 0x22 && poison_px[2] == 0xDD && poison_px[3] == 0xFF);
        glBindFramebuffer(GL_FRAMEBUFFER, target_fb);
        glDeleteFramebuffers(1, &pf);
        glDeleteTextures(1, &pt);
        CHECK(glGetError() == GL_NO_ERROR);
        if (poison_px[0] == 0xEE && poison_px[1] == 0x22 && poison_px[2] == 0xDD && poison_px[3] == 0xFF) {
          printf("gles_render: new_texture_storage_poisoned ok\n");
        }
      }

      // 25) Progressive blur partial-subrect / scissored invalidate guard, initial level_tex zero-clear,
      //     and glass-slot cache budget reuse (no per-frame glTexStorage2D/glDeleteTextures thrash at cap):
      {
        int f0 = failed;
        CHECK(fb_invalidates_while_scissored == 0);
        double saved_w = cur_w, saved_h = cur_h, saved_sc = cur_scale;
        int saved_fw = fb_w, saved_fh = fb_h;
        GLuint saved_tfb = target_fb;

        // (a) Partial-width progressive blur with bare adaptive text below the scrim (forces vis_y > 0 scissor
        //     and w < out->w): must NEVER call glInvalidateFramebuffer while scissored or on partial subrects,
        //     must leave newly allocated slot padding cleanly zeroed, and must match fresh render byte-for-byte.
        {
          glass_free();
          cur_w = 240.0; cur_h = 200.0; cur_scale = 2.0;
          fb_w = 480; fb_h = 400;
          GLuint tmp_tex = 0, tmp_fb = 0;
          glGenTextures(1, &tmp_tex);
          glBindTexture(GL_TEXTURE_2D, tmp_tex);
          glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
          glGenFramebuffers(1, &tmp_fb);
          glBindFramebuffer(GL_FRAMEBUFFER, tmp_fb);
          glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tmp_tex, 0);
          target_fb = tmp_fb;

          fb_invalidates = 0;
          fb_invalidates_while_scissored = 0;
          float sc[3 * MB_INST];
          // Striped background under the top bar
          rect_at(sc + 0 * MB_INST, 0, 0, cur_w, cur_h, 0, 0.15, 0.25, 0.45, 0, cur_w, cur_h);
          // Swiped progressive blur scrim clipped to [pane_x=37, cur_w) x [0, 58]: w = 406 < 512 bucket, h = 116 < 128
          rect_at(sc + 1 * MB_INST, 37, 0, cur_w - 37, 58, 5, 0.08, 0.08, 0.09, -1, cur_w, cur_h);
          sc[1 * MB_INST + 6] = 1.0f;
          sc[1 * MB_INST + 7] = 12.0f;
          sc[1 * MB_INST + 11] = 0.94f;
          sc[1 * MB_INST + 15] = 1.0f;
          sc[1 * MB_INST + 16] = 37.0f; sc[1 * MB_INST + 17] = 0.0f;
          sc[1 * MB_INST + 18] = (float)cur_w; sc[1 * MB_INST + 19] = 58.0f;
          sc[1 * MB_INST + 22] = -1.0f;
          sc[1 * MB_INST + 54] = 58.0f; sc[1 * MB_INST + 55] = 44.0f;
          // Bare adaptive word extending below y1=58 (cy=68, hy=8 -> y=76) so grab_of sets vis_y > 0 and triggers prog scissor
          rect_at(sc + 2 * MB_INST, 90, 60, 60, 16, 7, 1.0, 1.0, 1.0, 0, cur_w, cur_h);
          sc[2 * MB_INST + 21] = 120.0f;
          sc[2 * MB_INST + 22] = 68.0f;
          sc[2 * MB_INST + 23] = -(30.0f * 4096.0f + 8.0f);

          canvas_ok = 0;
          gl_present(sc, 3, 0.08, 0.08, 0.09);
          CHECK(fb_invalidates_while_scissored == 0);
          CHECK(fb_invalidates == 0);

          // Regression guards for slot padding cleanliness and cache-hit parity: new storage comes poisoned
          // (tex_poison_2d, 24z), not zeroed as llvmpipe leaves it, so the padding texel at (bw - 1, bh - 1) of the
          // allocated progressive slot, never written by the blur, reads zero only through level_tex's own clear.
          glass_slot *prog_slot = NULL;
          for (int i = 0; i < MB_GLASS_SLOTS; i++) {
            if (slots[i].valid && slots[i].bt && slots[i].grab.progressive) { prog_slot = &slots[i]; break; }
          }
          CHECK(prog_slot != NULL);
          if (prog_slot) {
            CHECK(prog_slot->grab.vis_y > 0);
            // (the slot half size, Grab.half: the blur's (w + 1) / 2 x (h + 1) / 2 within it, padded past it)
            CHECK(prog_slot->grab.half);
            CHECK(grab_slot_k(&prog_slot->grab) == 1);
            CHECK(prog_slot->bw > (prog_slot->grab.w + 1) / 2 && prog_slot->bh > (prog_slot->grab.h + 1) / 2);
            uint8_t pad_px[4] = {255, 255, 255, 255};
            glBindFramebuffer(GL_READ_FRAMEBUFFER, prog_slot->bfb);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glReadPixels(prog_slot->bw - 1, prog_slot->bh - 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pad_px);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, target_fb);
            CHECK(pad_px[0] == 0 && pad_px[1] == 0 && pad_px[2] == 0 && pad_px[3] == 0);
          }

          // Re-render same scene with cache hit and compare against fresh render
          unsigned char *px_first = pixels_of_fb(target_fb);
          canvas_ok = 0;
          gl_present(sc, 3, 0.08, 0.08, 0.09);
          unsigned char *px_cached = pixels_of_fb(target_fb);
          CHECK(memcmp(px_first, px_cached, (size_t)fb_w * (size_t)fb_h * 4u) == 0);
          free(px_first);
          free(px_cached);

          // Positive check: a full-bucket (w == dst->w && h == dst->h) un-scissored progressive blur
          // DOES invoke glInvalidateFramebuffer on the exact-sized destination (proves hook is active).
          {
            glass_free();
            fb_invalidates = 0;
            fb_invalidates_while_scissored = 0;
            float full_sc[2 * MB_INST];
            rect_at(full_sc + 0 * MB_INST, 0, 0, cur_w, cur_h, 0, 0.2, 0.3, 0.4, 0, cur_w, cur_h);
            // 240pt x 128pt @2x = 480px x 256px, its half size slot 240 x 128 (the width lv[1]'s whole, 480 / 2; the
            // height an exact 128px bucket; no bare text -> no scissor)
            rect_at(full_sc + 1 * MB_INST, 0, 0, 240, 128, 5, 0.08, 0.08, 0.09, -1, cur_w, cur_h);
            full_sc[1 * MB_INST + 6] = 1.0f;
            full_sc[1 * MB_INST + 7] = 12.0f;
            full_sc[1 * MB_INST + 11] = 0.94f;
            full_sc[1 * MB_INST + 15] = 1.0f;
            full_sc[1 * MB_INST + 16] = 0.0f; full_sc[1 * MB_INST + 17] = 0.0f;
            full_sc[1 * MB_INST + 18] = 240.0f; full_sc[1 * MB_INST + 19] = 128.0f;
            full_sc[1 * MB_INST + 22] = -1.0f;
            full_sc[1 * MB_INST + 54] = 128.0f; full_sc[1 * MB_INST + 55] = 88.0f;
            canvas_ok = 0;
            gl_present(full_sc, 2, 0.08, 0.08, 0.09);
            CHECK(fb_invalidates > 0);
            CHECK(fb_invalidates_while_scissored == 0);
          }

          glass_free();
          glDeleteFramebuffers(1, &tmp_fb);
          glDeleteTextures(1, &tmp_tex);
        }

        // (b) Same-tid 3-slot cap + A->B->C->A hit preservation + multi-tid byte-budget steady-state reuse:
        //     1) Continuous swipe on one glass group (tid=-1) caps at 3 cached textures (3 MiB < 4 MiB cap) with zero
        //        glTexStorage2D allocations from step 3 onwards, while preserving A->B->C->A cache hits.
        //     2) Multi-tid captures filling MB_GLASS_CACHE_MAX_BYTES (4 MiB) reuse LRU matching t2 textures with zero
        //        per-frame glTexStorage2D allocations.
        {
          // (slots of 1 MiB each, as a whole size progressive blur's: prog_half_off, the cache's sums as they were)
          prog_half_off = 1;
          glass_free();
          cur_w = 256.0; cur_h = 256.0; cur_scale = 2.0;
          fb_w = 512; fb_h = 512;
          GLuint tmp_tex = 0, tmp_fb = 0;
          glGenTextures(1, &tmp_tex);
          glBindTexture(GL_TEXTURE_2D, tmp_tex);
          glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
          glGenFramebuffers(1, &tmp_fb);
          glBindFramebuffer(GL_FRAMEBUFFER, tmp_fb);
          glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tmp_tex, 0);
          target_fb = tmp_fb;

          // 1) Single-tid continuous swipe: each progressive capture is ~500x500 -> 512x512x4B = 1 MiB.
          //    After 3 frames, tid=-1 holds 3 slots (3 MiB) and the next 7 swipe frames allocate 0 new textures.
          float sc[2 * MB_INST];
          for (int step = 0; step < 10; step++) {
            if (step == 3) {
              CHECK(slots_total_bytes() == (size_t)3 * 1024 * 1024);
              sim_rgb10a2_2d_calls = 0;
            }
            float px = 2.0f + (float)step * 1.0f;
            rect_at(sc + 0 * MB_INST, 0, 0, cur_w, cur_h, 0, 0.1 + 0.01 * (step % 5), 0.12, 0.16, 0, cur_w, cur_h);
            rect_at(sc + 1 * MB_INST, px, 0, cur_w - px, 250, 5, 0.08, 0.08, 0.09, -1, cur_w, cur_h);
            sc[1 * MB_INST + 6] = 1.0f;
            sc[1 * MB_INST + 7] = 10.0f;
            sc[1 * MB_INST + 11] = 0.94f;
            sc[1 * MB_INST + 15] = 1.0f;
            sc[1 * MB_INST + 16] = px; sc[1 * MB_INST + 17] = 0.0f;
            sc[1 * MB_INST + 18] = (float)cur_w; sc[1 * MB_INST + 19] = 250.0f;
            sc[1 * MB_INST + 22] = -1.0f;
            sc[1 * MB_INST + 54] = 250.0f; sc[1 * MB_INST + 55] = 120.0f;
            canvas_ok = 0;
            gl_present(sc, 2, 0.08, 0.08, 0.09);
          }
          CHECK(sim_rgb10a2_2d_calls == 0);
          CHECK(slots_total_bytes() == (size_t)3 * 1024 * 1024);

          // 2) A->B->C->A cache-hit check on the same tid=-1: steps 7, 8, 9 are all kept,
          //    so returning to step 7 must hit cache with 0 blurs_made.
          {
            int b_before = blurs_made;
            float px = 2.0f + 7.0f * 1.0f;
            rect_at(sc + 0 * MB_INST, 0, 0, cur_w, cur_h, 0, 0.1 + 0.01 * (7 % 5), 0.12, 0.16, 0, cur_w, cur_h);
            rect_at(sc + 1 * MB_INST, px, 0, cur_w - px, 250, 5, 0.08, 0.08, 0.09, -1, cur_w, cur_h);
            sc[1 * MB_INST + 6] = 1.0f;
            sc[1 * MB_INST + 7] = 10.0f;
            sc[1 * MB_INST + 11] = 0.94f;
            sc[1 * MB_INST + 15] = 1.0f;
            sc[1 * MB_INST + 16] = px; sc[1 * MB_INST + 17] = 0.0f;
            sc[1 * MB_INST + 18] = (float)cur_w; sc[1 * MB_INST + 19] = 250.0f;
            sc[1 * MB_INST + 22] = -1.0f;
            sc[1 * MB_INST + 54] = 250.0f; sc[1 * MB_INST + 55] = 120.0f;
            canvas_ok = 0;
            gl_present(sc, 2, 0.08, 0.08, 0.09);
            CHECK(blurs_made == b_before);
          }

          // 3) Multi-tid budget cap reuse: distinct tids (-2..-9) fill the 4 MiB cap (4 x 1 MiB) and
          //    subsequent distinct tids reuse LRU matching t2 textures with 0 new RGB10_A2 allocations.
          for (int step = 0; step < 8; step++) {
            if (step == 1) {
              CHECK(slots_total_bytes() == MB_GLASS_CACHE_MAX_BYTES);
              sim_rgb10a2_2d_calls = 0;
            }
            int tid_v = -(2 + step);
            float px = 2.0f + (float)step * 1.0f;
            rect_at(sc + 0 * MB_INST, 0, 0, cur_w, cur_h, 0, 0.2 + 0.01 * (step % 5), 0.14, 0.18, 0, cur_w, cur_h);
            rect_at(sc + 1 * MB_INST, px, 0, cur_w - px, 250, 5, 0.08, 0.08, 0.09, tid_v, cur_w, cur_h);
            sc[1 * MB_INST + 6] = 1.0f;
            sc[1 * MB_INST + 7] = 10.0f;
            sc[1 * MB_INST + 11] = 0.94f;
            sc[1 * MB_INST + 15] = 1.0f;
            sc[1 * MB_INST + 16] = px; sc[1 * MB_INST + 17] = 0.0f;
            sc[1 * MB_INST + 18] = (float)cur_w; sc[1 * MB_INST + 19] = 250.0f;
            sc[1 * MB_INST + 22] = -1.0f;
            sc[1 * MB_INST + 54] = 250.0f; sc[1 * MB_INST + 55] = 120.0f;
            canvas_ok = 0;
            gl_present(sc, 2, 0.08, 0.08, 0.09);
          }
          CHECK(sim_rgb10a2_2d_calls == 0);
          CHECK(slots_total_bytes() <= MB_GLASS_CACHE_MAX_BYTES);
          CHECK(fb_invalidates_while_scissored == 0);

          // 4) Oversized scratch pyramid + small glass capture: after warming 3 slots for tid=-20 (so frame 4
          //    reuses an existing slot texture with zero level_tex init clears), every partial post_pass_ex clear
          //    into the oversized 512x512 scratch pyramid MUST be scissored to the small pass write rectangle.
          {
            for (int k = 0; k < 4; k++) {
              if (k == 3) {
                fb_scratch_clears_scissored = 0;
                fb_scratch_clears_unscissored = 0;
                fb_scratch_clear_max_w = 0;
                fb_scratch_clear_max_h = 0;
                scratch_clear_ignore_fb = target_fb;
                scratch_clear_ignore_fb2 = canvas_fb;
                track_scratch_clears = 1;
              }
              double bg = 0.30 + 0.05 * (double)k;
              rect_at(sc + 0 * MB_INST, 0, 0, cur_w, cur_h, 0, bg, 0.36, 0.38, 0, cur_w, cur_h);
              rect_at(sc + 1 * MB_INST, 20, 20, 60, 22, 6, 0.9, 0.9, 0.9, -20, cur_w, cur_h);
              sc[1 * MB_INST + 4] = 11.0f;
              sc[1 * MB_INST + 6] = 1.0f;
              sc[1 * MB_INST + 7] = 6.0f;
              sc[1 * MB_INST + 11] = 0.4f;
              sc[1 * MB_INST + 15] = 1.0f;
              sc[1 * MB_INST + 16] = 20.0f; sc[1 * MB_INST + 17] = 20.0f;
              sc[1 * MB_INST + 18] = 80.0f; sc[1 * MB_INST + 19] = 42.0f;
              sc[1 * MB_INST + 21] = 6.0f;
              canvas_ok = 0;
              gl_present(sc, 2, bg, 0.36, 0.38);
            }
            track_scratch_clears = 0;
            CHECK(fb_scratch_clears_scissored > 0);
            CHECK(fb_scratch_clears_unscissored == 0);
            CHECK(fb_scratch_clear_max_w < 512 && fb_scratch_clear_max_h < 512);
          }

          glass_free();
          prog_half_off = 0;
          glDeleteFramebuffers(1, &tmp_fb);
          glDeleteTextures(1, &tmp_tex);
        }

        target_fb = saved_tfb;
        fb_w = saved_fw; fb_h = saved_fh;
        cur_w = saved_w; cur_h = saved_h; cur_scale = saved_sc;
        glBindFramebuffer(GL_FRAMEBUFFER, target_fb);
        CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
        if (failed == f0) {
          printf("gles_render: prog_blur_invalidate_guard_and_budget_reuse ok\n");
        }
      }
    }
  }

  // Wave G4: mb_render_trim() releases transient glass/blur/readback/canvas/segs_tex VRAM and subsequent frames
  // rebuild cleanly with zero GL errors; mb_render_take_gpu_error() reports & clears sticky OOM without glGetError().
  SEG(trim_gpu_error) {
    int f0 = failed;
    int saved_off = offscreen;
    offscreen = 0;
    ensure_canvas();
    CHECK(canvas_fb != 0 && canvas_tex != 0);
    mb_render_trim();
    CHECK(canvas_fb == 0 && canvas_tex == 0 && canvas_ok == 0);
    CHECK(lv[0].t == 0 && read_fb == 0);
    CHECK(inst_tex == 0 && inst_tex_rows == 0 && inst_rings_empty());
    CHECK(epoxy_glGetError() == GL_NO_ERROR);
    offscreen = saved_off;
    // Verify subsequent frame rebuilds the instances' texture & renders cleanly after trim.
    float post_trim[MB_INST];
    memset(post_trim, 0, sizeof post_trim);
    post_trim[0] = 0.0f; post_trim[1] = 0.0f; post_trim[2] = 64.0f; post_trim[3] = 64.0f;
    post_trim[8] = 0.2f; post_trim[9] = 0.6f; post_trim[10] = 0.9f; post_trim[11] = 1.0f;
    post_trim[16] = -1e9f; post_trim[17] = -1e9f; post_trim[18] = 1e9f; post_trim[19] = 1e9f;
    gl_present(post_trim, 1, 0.0, 0.0, 0.0);
    CHECK(inst_tex != 0 && inst_tex_rows >= 1);
    CHECK(epoxy_glGetError() == GL_NO_ERROR);
    int err_before = gl_error_checks;
    CHECK(mb_render_take_gpu_error() == 0);
    gl_oom_seen = 1;
    CHECK(mb_render_take_gpu_error() == 1);
    CHECK(mb_render_take_gpu_error() == 0);
    CHECK(gl_error_checks == err_before);
    if (failed == f0) {
      printf("gles_render: trim_and_gpu_error_flags ok\n");
    }
  }

  // Rounded-clip corner culling, bands.h rounded-clip flat pieces, off-clip collapse, and groups.h rounded-clip culling.
  SEG(rounded_clip_bands) {
    int f0 = failed;
    // (a) Interior rects inside rc=24 (smooth s=1.0, partial s=0.5, sharp s=0.0) match rc=0 bit-for-bit,
    //     and sharp interior rects qualify for is_simple_rect() -> prog_rect.
    const float smooths[3] = {1.0f, 0.5f, 0.0f};
    for (int si = 0; si < 3; si++) {
      float rs = smooths[si];
      float sc_rc[3 * MB_INST], sc_sq[2 * MB_INST];
      rect_at(sc_rc + 0 * MB_INST, 20, 60, 110, 180, 0, 0.18, 0.48, 0.82, 0, cur_w, cur_h);
      sc_rc[0 * MB_INST + 16] = 4.0f; sc_rc[0 * MB_INST + 17] = 4.0f;
      sc_rc[0 * MB_INST + 18] = 146.0f; sc_rc[0 * MB_INST + 19] = 296.0f;
      sc_rc[0 * MB_INST + 24] = sc_rc[0 * MB_INST + 25] = sc_rc[0 * MB_INST + 26] = sc_rc[0 * MB_INST + 27] = 24.0f;
      sc_rc[0 * MB_INST + 28] = sc_rc[0 * MB_INST + 29] = sc_rc[0 * MB_INST + 30] = sc_rc[0 * MB_INST + 31] = rs;
      round_clip_of(sc_rc + 0 * MB_INST);
      // Rounded bubble inside interior
      rect_at(sc_rc + 1 * MB_INST, 30, 100, 90, 60, 0, 0.88, 0.32, 0.25, 0, cur_w, cur_h);
      sc_rc[1 * MB_INST + 4] = 14.0f;
      sc_rc[1 * MB_INST + 36] = sc_rc[1 * MB_INST + 37] = sc_rc[1 * MB_INST + 38] = sc_rc[1 * MB_INST + 39] = 14.0f;
      sc_rc[1 * MB_INST + 16] = 4.0f; sc_rc[1 * MB_INST + 17] = 4.0f;
      sc_rc[1 * MB_INST + 18] = 146.0f; sc_rc[1 * MB_INST + 19] = 296.0f;
      sc_rc[1 * MB_INST + 24] = sc_rc[1 * MB_INST + 25] = sc_rc[1 * MB_INST + 26] = sc_rc[1 * MB_INST + 27] = 24.0f;
      sc_rc[1 * MB_INST + 28] = sc_rc[1 * MB_INST + 29] = sc_rc[1 * MB_INST + 30] = sc_rc[1 * MB_INST + 31] = rs;
      round_clip_of(sc_rc + 1 * MB_INST);

      // Off-clip rect strictly outside clip -> must collapse with 0 pixels written
      rect_at(sc_rc + 2 * MB_INST, 152, 100, 30, 30, 0, 0.95, 0.1, 0.1, 0, cur_w, cur_h);
      sc_rc[2 * MB_INST + 16] = 4.0f; sc_rc[2 * MB_INST + 17] = 4.0f;
      sc_rc[2 * MB_INST + 18] = 146.0f; sc_rc[2 * MB_INST + 19] = 296.0f;
      sc_rc[2 * MB_INST + 24] = sc_rc[2 * MB_INST + 25] = sc_rc[2 * MB_INST + 26] = sc_rc[2 * MB_INST + 27] = 24.0f;
      sc_rc[2 * MB_INST + 28] = sc_rc[2 * MB_INST + 29] = sc_rc[2 * MB_INST + 30] = sc_rc[2 * MB_INST + 31] = rs;
      round_clip_of(sc_rc + 2 * MB_INST);

      CHECK(is_simple_rect(sc_rc, 0) == 1);
      memcpy(sc_sq, sc_rc, 2 * MB_INST * sizeof(float));
      for (int k = 0; k < 2; k++) {
        sc_sq[k * MB_INST + 24] = sc_sq[k * MB_INST + 25] = sc_sq[k * MB_INST + 26] = sc_sq[k * MB_INST + 27] = 0.0f;
      }
      gl_present(sc_rc, 3, 0.95, 0.95, 0.96);
      unsigned char *px_rc = pixels_of_fb(test_fb);
      gl_present(sc_sq, 2, 0.95, 0.95, 0.96);
      unsigned char *px_sq = pixels_of_fb(test_fb);
      CHECK(max_pixel_diff(px_rc, px_sq, px_bytes) == 0);
      free(px_rc);
      free(px_sq);
    }

    // (b) Full-panel rounded clip rendered with bands.h flat pieces matches non-piece path (offscreen clip_out) bit-exact,
    //     and active clip_out hole (orc < 0) + corner clipping are strictly preserved.
    {
      GLuint saved_tfb = target_fb;
      int saved_fw = fb_w, saved_fh = fb_h;
      double saved_w = cur_w, saved_h = cur_h;
      GLuint p_tex = 0, p_fb = 0;
      fb_w = 600; fb_h = 600; cur_w = 300.0; cur_h = 300.0;
      glGenTextures(1, &p_tex);
      glBindTexture(GL_TEXTURE_2D, p_tex);
      glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
      glGenFramebuffers(1, &p_fb);
      glBindFramebuffer(GL_FRAMEBUFFER, p_fb);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, p_tex, 0);
      target_fb = p_fb;
      size_t p_bytes = (size_t)fb_w * (size_t)fb_h * 4u;

      float p_flat[MB_INST], p_ref[MB_INST];
      rect_at(p_flat, 4, 4, 292, 292, 0, 0.22, 0.52, 0.84, 0, cur_w, cur_h);
      p_flat[4] = 28.0f;
      p_flat[36] = p_flat[37] = p_flat[38] = p_flat[39] = 28.0f;
      p_flat[16] = 4.0f; p_flat[17] = 4.0f; p_flat[18] = 296.0f; p_flat[19] = 296.0f;
      p_flat[24] = p_flat[25] = p_flat[26] = p_flat[27] = 28.0f;
      p_flat[28] = p_flat[29] = p_flat[30] = p_flat[31] = 1.0f;
      round_clip_of(p_flat);
      MBStrip st[MB_STRIPS];
      CHECK(mb_bands(p_flat, 0, 1, (float)cur_scale, mb_strip(0, 0, fb_w, fb_h), st) > 0);
      memcpy(p_ref, p_flat, sizeof p_ref);
      // Offscreen negative orc disables mb_pieces cleanly while leaving every viewport pixel identical.
      p_ref[40] = 500.0f; p_ref[41] = 500.0f; p_ref[42] = 520.0f; p_ref[43] = 520.0f;
      p_ref[44] = p_ref[45] = p_ref[46] = p_ref[47] = -6.0f;
      CHECK(mb_bands(p_ref, 0, 1, (float)cur_scale, mb_strip(0, 0, fb_w, fb_h), st) == -1);
      CHECK(is_simple_rect(p_ref, 0) == 0);
      gl_present(p_flat, 1, 0.96, 0.95, 0.94);
      unsigned char *pf = pixels_of_fb(p_fb);
      gl_present(p_ref, 1, 0.96, 0.95, 0.94);
      unsigned char *pr = pixels_of_fb(p_fb);
      CHECK(max_pixel_diff(pf, pr, p_bytes) == 0);
      free(pf);
      free(pr);

      // Active clip_out hole in the center must cut out pixels to clear color.
      p_ref[40] = 130.0f; p_ref[41] = 130.0f; p_ref[42] = 170.0f; p_ref[43] = 170.0f;
      p_ref[44] = p_ref[45] = p_ref[46] = p_ref[47] = -10.0f;
      p_ref[48] = p_ref[49] = p_ref[50] = p_ref[51] = 1.0f;
      gl_present(p_ref, 1, 1.0, 1.0, 1.0);
      unsigned char *ph = pixels_of_fb(p_fb);
      // GL readPixels y is bottom-up: center (150pt, 150pt) -> (300px, fb_h - 300px = 300px)
      size_t h_idx = ((size_t)(fb_h - 300) * (size_t)fb_w + 300u) * 4u;
      CHECK(ph[h_idx + 0] == 255 && ph[h_idx + 1] == 255 && ph[h_idx + 2] == 255);
      // Corner outside rounded radius (6pt, 6pt) -> (12px, fb_h - 12px = 588px) must be clipped (white)
      size_t c_idx = ((size_t)(fb_h - 12) * (size_t)fb_w + 12u) * 4u;
      CHECK(ph[c_idx + 0] == 255 && ph[c_idx + 1] == 255 && ph[c_idx + 2] == 255);
      free(ph);

      glDeleteFramebuffers(1, &p_fb);
      glDeleteTextures(1, &p_tex);
      target_fb = saved_tfb;
      fb_w = saved_fw; fb_h = saved_fh;
      cur_w = saved_w; cur_h = saved_h;
      glBindFramebuffer(GL_FRAMEBUFFER, target_fb);
    }

    // (c) groups.h leaf group culling with rounded shapes (60..63 whole): the header's clip cuts the square cut alone,
    //     hard; a group past it culled at once, an inverted square cut culled, a rounded shape's rect culling too.
    {
      float grp_inst[2 * MB_INST];
      double grp_moves[2] = {0.0, 0.0};
      rect_at(grp_inst + 0 * MB_INST, 20, 20, 40, 20, 0, 0.3, 0.6, 0.9, 0, 150, 300);
      grp_inst[0 * MB_INST + 16] = 10.0f; grp_inst[0 * MB_INST + 17] = 10.0f;
      grp_inst[0 * MB_INST + 18] = 140.0f; grp_inst[0 * MB_INST + 19] = 290.0f;
      grp_inst[0 * MB_INST + 24] = grp_inst[0 * MB_INST + 25] = grp_inst[0 * MB_INST + 26] = grp_inst[0 * MB_INST + 27] = 24.0f;
      round_clip_of(grp_inst + 0 * MB_INST);
      rect_at(grp_inst + 1 * MB_INST, 70, 20, 40, 20, 0, 0.9, 0.3, 0.2, 0, 150, 300);
      grp_inst[1 * MB_INST + 16] = 10.0f; grp_inst[1 * MB_INST + 17] = 10.0f;
      grp_inst[1 * MB_INST + 18] = 140.0f; grp_inst[1 * MB_INST + 19] = 290.0f;
      grp_inst[1 * MB_INST + 24] = grp_inst[1 * MB_INST + 25] = grp_inst[1 * MB_INST + 26] = grp_inst[1 * MB_INST + 27] = 24.0f;
      round_clip_of(grp_inst + 1 * MB_INST);
      mb_host_group_set(9901, grp_inst, grp_moves, 2);
      mb_group *mg = mb_group_find(9901);
      CHECK(mg != NULL && mg->all_cullable == 1 && mg->all_unclipped == 0);

      // Off-cut header (group translated to y=400, cut [0, 0, 150, 300]) -> O(1) culled to 0.
      float frame[2 * MB_INST], out_f[2 * MB_INST];
      memset(frame, 0, sizeof frame);
      frame[0] = 0.0f; frame[1] = 400.0f; frame[5] = MB_GROUP_HEAD;
      frame[12] = 9901.0f; frame[13] = 0.0f; frame[14] = 2.0f;
      frame[16] = 0.0f; frame[17] = 0.0f; frame[18] = 150.0f; frame[19] = 300.0f;
      CHECK(mb_groups_floats(out_f, frame, 2) == 0);

      // On-cut header (dy=0) -> both instances kept, their rounded shapes whole.
      frame[1] = 0.0f;
      CHECK(mb_groups_floats(out_f, frame, 2) == 2);
      CHECK(out_f[60] == 10.0f && out_f[63] == 290.0f && out_f[24] == 24.0f);

      // A square cut the header leaves inverted (its own from x=500, the header's to x=300) draws nothing: culled.
      float inv_inst[MB_INST];
      double inv_moves[1] = {0.0};
      rect_at(inv_inst, 499, 20, 4, 20, 0, 0.8, 0.2, 0.4, 0, 600, 300);
      inv_inst[16] = 500.0f; inv_inst[17] = 10.0f; inv_inst[18] = 600.0f; inv_inst[19] = 290.0f;
      inv_inst[24] = inv_inst[25] = inv_inst[26] = inv_inst[27] = 24.0f;
      round_clip_of(inv_inst);
      mb_host_group_set(9902, inv_inst, inv_moves, 1);
      float inv_frame[MB_INST];
      memset(inv_frame, 0, sizeof inv_frame);
      inv_frame[5] = MB_GROUP_HEAD; inv_frame[12] = 9902.0f; inv_frame[14] = 1.0f;
      inv_frame[16] = 0.0f; inv_frame[17] = 0.0f; inv_frame[18] = 300.0f; inv_frame[19] = 300.0f;
      CHECK(mb_groups_floats(out_f, inv_frame, 1) == 0);

      // A rounded shape moving with the group (bits 14..17): kept where it moves, culled once wholly past the header.
      float mov_inst[MB_INST];
      double mov_moves[1] = {(double)(1 | 2 | 4 | 8 | (1 << 14) | (1 << 15) | (1 << 16) | (1 << 17))};
      rect_at(mov_inst, 20, 20, 40, 20, 0, 0.4, 0.7, 0.2, 0, 150, 300);
      mov_inst[16] = 10.0f; mov_inst[17] = 10.0f; mov_inst[18] = 140.0f; mov_inst[19] = 290.0f;
      mov_inst[24] = mov_inst[25] = mov_inst[26] = mov_inst[27] = 24.0f;
      round_clip_of(mov_inst);
      mb_host_group_set(9903, mov_inst, mov_moves, 1);
      float mov_frame[MB_INST];
      memset(mov_frame, 0, sizeof mov_frame);
      mov_frame[5] = MB_GROUP_HEAD; mov_frame[12] = 9903.0f; mov_frame[14] = 1.0f;
      mov_frame[16] = 0.0f; mov_frame[17] = 0.0f; mov_frame[18] = 150.0f; mov_frame[19] = 300.0f;
      mov_frame[1] = 30.0f;
      CHECK(mb_groups_floats(out_f, mov_frame, 1) == 1);
      CHECK(out_f[61] == 40.0f && out_f[63] == 320.0f && out_f[19] == 300.0f);
      mov_frame[1] = 400.0f;
      CHECK(mb_groups_floats(out_f, mov_frame, 1) == 0);
      mb_host_group_drop(9901);
      mb_host_group_drop(9902);
      mb_host_group_drop(9903);

      // A second positive rounded shape (40..51): the header cuts neither shape, its rect culling too.
      float out_inst[MB_INST];
      double out_moves[1] = {0.0};
      rect_at(out_inst, 20, 20, 40, 20, 0, 0.2, 0.5, 0.9, 0, 150, 300);
      out_inst[16] = 10.0f; out_inst[17] = 10.0f; out_inst[18] = 140.0f; out_inst[19] = 290.0f;
      out_inst[24] = out_inst[25] = out_inst[26] = out_inst[27] = 24.0f;
      round_clip_of(out_inst);
      out_inst[40] = 10.0f; out_inst[41] = 10.0f; out_inst[42] = 140.0f; out_inst[43] = 290.0f;
      out_inst[44] = out_inst[45] = out_inst[46] = out_inst[47] = 16.0f;
      mb_host_group_set(9904, out_inst, out_moves, 1);
      float out_frame[MB_INST];
      memset(out_frame, 0, sizeof out_frame);
      out_frame[5] = MB_GROUP_HEAD; out_frame[12] = 9904.0f; out_frame[14] = 1.0f;
      out_frame[16] = 0.0f; out_frame[17] = 0.0f; out_frame[18] = 150.0f; out_frame[19] = 300.0f;
      out_frame[1] = 400.0f;
      CHECK(mb_groups_floats(out_f, out_frame, 1) == 0);
      out_frame[1] = 0.0f;
      CHECK(mb_groups_floats(out_f, out_frame, 1) == 1);
      CHECK(out_f[40] == 10.0f && out_f[43] == 290.0f && out_f[44] == 16.0f);
      mb_host_group_drop(9904);
    }

    // (d) VS per-corner culling right on the s < 1 (1.75*r capsule-tail) boundary:
    //     compare a quad inside clip hugging the TL 1.75*r zone against a reference touching clip.x (which keeps all 4 rc)
    //     masked to the quad's interior — every pixel in the quad must match bit-for-bit.
    for (int si = 0; si < 2; si++) {
      float rs = si == 0 ? 0.0f : 0.5f;
      float q_culled[MB_INST], q_full[MB_INST];
      // clip = [4, 4, 146, 296], rc = 24 -> 1.75*24 = 42 -> TL zone [4..46] x [4..46].
      // Place quad at [10, 10, 40, 40] (strictly inside clip+ep, overlapping TL 1.75*r zone, clear of TR/BR/BL).
      rect_at(q_culled, 10, 10, 40, 40, 0, 0.2, 0.7, 0.4, 0, cur_w, cur_h);
      q_culled[16] = 4.0f; q_culled[17] = 4.0f; q_culled[18] = 146.0f; q_culled[19] = 296.0f;
      q_culled[24] = q_culled[25] = q_culled[26] = q_culled[27] = 24.0f;
      q_culled[28] = q_culled[29] = q_culled[30] = q_culled[31] = rs;
      round_clip_of(q_culled);
      // Reference: same quad rotated by 1e-7 rad (forces VS to skip unrotated corner-culling path, keeping all 4 rc).
      memcpy(q_full, q_culled, sizeof q_full);
      q_full[32] = 1e-7f; q_full[33] = 30.0f; q_full[34] = 30.0f;
      gl_present(q_culled, 1, 0.95, 0.95, 0.96);
      unsigned char *pc = pixels_of_fb(test_fb);
      gl_present(q_full, 1, 0.95, 0.95, 0.96);
      unsigned char *pf = pixels_of_fb(test_fb);
      CHECK(max_pixel_diff(pc, pf, px_bytes) == 0);
      free(pc);
      free(pf);
    }

    CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
    if (failed == f0) {
      printf("gles_render: rounded_clip_culling_bands_and_groups ok\n");
    }
  }

  // 24) bands.h mb_pieces parity for filled+bordered rects (regular, translucent, negative-alpha cutout, thick)
  //     and tailed speech bubbles (pad_w=-1/-2, bordered translucent @3x, a[4]-only fallback, ts=0.55 clamp):
  //     each must take the flat-interior path and match the non-piece reference bit-for-bit.
  SEG(bands_border) {
    int f0 = failed;
    struct {
      const char *name;
      float bw, ba, pad_w, rr, rc, fill_a, scale;
      float w, h;
      int only_a4;
    } cases[8] = {
      {"regular_border", 2.0f, 0.85f, 0.0f, 18.0f, 0.0f, 1.0f, 2.0f, 320.0f, 260.0f, 0},
      {"cutout_border_r42", 1.0f, -1.0f, 0.0f, 42.0f, 0.0f, 1.0f, 2.0f, 320.0f, 260.0f, 0},
      {"translucent_border_3x", 3.0f, 0.75f, 0.0f, 20.0f, 0.0f, 0.65f, 3.0f, 320.0f, 260.0f, 0},
      {"thick_border", 10.0f, 1.0f, 0.0f, 20.0f, 0.0f, 1.0f, 2.0f, 320.0f, 260.0f, 0},
      {"tail_right_rc", 0.0f, 0.0f, -1.0f, 18.0f, 24.0f, 1.0f, 2.0f, 320.0f, 260.0f, 0},
      {"tail_left_border_3x", 1.5f, 0.9f, -2.0f, 18.0f, 0.0f, 0.72f, 3.0f, 320.0f, 260.0f, 0},
      {"tail_right_only_a4", 0.0f, 0.0f, -1.0f, 16.0f, 0.0f, 1.0f, 2.0f, 320.0f, 260.0f, 1},
      {"tail_ts_min_055", 0.0f, 0.0f, -1.0f, 0.0f, 0.0f, 1.0f, 3.0f, 960.0f, 19.5f, 0},
    };
    int save_fb_w = fb_w, save_fb_h = fb_h;
    double save_w = cur_w, save_h = cur_h, save_sc = cur_scale;
    GLuint save_target = target_fb;
    for (int ci = 0; ci < 8; ci++) {
      double sc = (double)cases[ci].scale;
      double lw = cases[ci].w + 80.0;
      double lh = cases[ci].h + 60.0;
      int bw_px = (int)(lw * sc + 0.5), bh_px = (int)(lh * sc + 0.5);
      GLuint b_tex = 0, b_fb = 0;
      glGenTextures(1, &b_tex);
      glBindTexture(GL_TEXTURE_2D, b_tex);
      glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, bw_px, bh_px);
      glGenFramebuffers(1, &b_fb);
      glBindFramebuffer(GL_FRAMEBUFFER, b_fb);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, b_tex, 0);
      fb_w = bw_px; fb_h = bh_px; cur_w = lw; cur_h = lh; cur_scale = sc; target_fb = b_fb;
      size_t b_bytes = (size_t)bw_px * (size_t)bh_px * 4u;
      MBStrip to = mb_strip(0, 0, fb_w, fb_h);
      float a[MB_INST], b[MB_INST];
      rect_at(a, 30, 20, cases[ci].w, cases[ci].h, 0, 0.30, 0.62, 0.88, 0, cur_w, cur_h);
      a[11] = cases[ci].fill_a;
      a[4] = cases[ci].rr;
      if (!cases[ci].only_a4) { a[36] = a[37] = a[38] = a[39] = cases[ci].rr; }
      a[6] = cases[ci].bw;
      a[12] = 0.15f; a[13] = 0.25f; a[14] = 0.35f; a[15] = cases[ci].ba;
      a[23] = cases[ci].pad_w;
      if (cases[ci].rc > 0.0f) {
        a[16] = 20.0f; a[17] = 10.0f; a[18] = (float)(lw - 20.0); a[19] = (float)(lh - 10.0);
        a[24] = a[25] = a[26] = a[27] = cases[ci].rc;
        a[28] = a[29] = a[30] = a[31] = 1.0f;
        round_clip_of(a);
      }
      MBStrip st[MB_STRIPS];
      int nb = mb_bands(a, 0, 1, (float)cur_scale, to, st);
      CHECK(nb > 0);
      int flat_n = 0;
      for (int k = 0; k < nb; k++) if (st[k].flat) flat_n++;
      CHECK(flat_n > 0);
      // Offscreen negative orc bypasses mb_pieces without affecting any viewport pixel.
      memcpy(b, a, sizeof b);
      b[40] = (float)(lw + 500.0); b[41] = (float)(lh + 500.0);
      b[42] = (float)(lw + 520.0); b[43] = (float)(lh + 520.0);
      b[44] = b[45] = b[46] = b[47] = -4.0f;
      CHECK(mb_bands(b, 0, 1, (float)cur_scale, to, st) == -1);
      gl_present(a, 1, 0.95, 0.95, 0.96);
      unsigned char *pa = pixels_of_fb(b_fb);
      gl_present(b, 1, 0.95, 0.95, 0.96);
      unsigned char *pb = pixels_of_fb(b_fb);
      int md = max_pixel_diff(pa, pb, b_bytes);
      CHECK(md == 0);
      free(pa); free(pb);
      glDeleteFramebuffers(1, &b_fb);
      glDeleteTextures(1, &b_tex);
    }
    // Negative cases: hollow bordered tail bubble & bare-text adaptive kind-0 must NOT use mb_bands.
    {
      MBStrip st[MB_STRIPS];
      MBStrip to = mb_strip(0, 0, 800, 640);
      float h[MB_INST];
      rect_at(h, 30, 20, 320, 260, 0, 0.3, 0.6, 0.8, 0, 400, 320);
      h[11] = 0.0f; h[6] = 1.5f; h[15] = 1.0f; h[23] = -1.0f;
      CHECK(mb_bands(h, 0, 1, 2.0f, to, st) == -1);
      rect_at(h, 30, 20, 320, 260, 0, 0.3, 0.6, 0.8, 0, 400, 320);
      h[21] = 60.0f; h[22] = 80.0f; h[23] = -(40.0f * 4096.0f + 20.0f);
      CHECK(mb_bands(h, 0, 1, 2.0f, to, st) == -1);
    }
    fb_w = save_fb_w; fb_h = save_fb_h; cur_w = save_w; cur_h = save_h; cur_scale = save_sc; target_fb = save_target;
    glBindFramebuffer(GL_FRAMEBUFFER, test_fb);
    CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
    if (failed == f0) {
      printf("gles_render: bands_border_and_tail_parity ok\n");
    }
  }

  // 24b) a card's shadow (kind 2 under it, blur 12) right before the card, opaque, its border not opaque (a cutout,
  //      15 below 0, or translucent): the shadow drawn in a ring round the card's inside less its border, the same
  //      bytes as both drawn whole (an outer clip cut out far off the target on both: neither in strips); the timed
  //      frame's pixels (gs_cover_strip) those of the strips drawn, well under the whole quads'.
  SEG(bands_shadow) {
    int f0 = failed;
    struct {
      const char *name;
      float bw, ba, scale;
    } cases[4] = {
        {"cutout_border", 1.0f, -1.0f, 2.0f},
        {"translucent_border", 3.0f, 0.4f, 2.0f},
        {"cutout_border_3x", 1.0f, -1.0f, 3.0f},
        {"translucent_border_3x", 1.5f, 0.4f, 3.0f},
    };
    int save_fb_w = fb_w, save_fb_h = fb_h;
    double save_w = cur_w, save_h = cur_h, save_sc = cur_scale;
    GLuint save_target = target_fb;
    for (int ci = 0; ci < 4; ci++) {
      double sc = (double)cases[ci].scale, lw = 420.0, lh = 360.0;
      int bw_px = (int)(lw * sc + 0.5), bh_px = (int)(lh * sc + 0.5);
      GLuint b_tex = 0, b_fb = 0;
      glGenTextures(1, &b_tex);
      glBindTexture(GL_TEXTURE_2D, b_tex);
      glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, bw_px, bh_px);
      glGenFramebuffers(1, &b_fb);
      glBindFramebuffer(GL_FRAMEBUFFER, b_fb);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, b_tex, 0);
      fb_w = bw_px; fb_h = bh_px; cur_w = lw; cur_h = lh; cur_scale = sc; target_fb = b_fb;
      size_t b_bytes = (size_t)bw_px * (size_t)bh_px * 4u;
      MBStrip to = mb_strip(0, 0, fb_w, fb_h);
      float a[2 * MB_INST], b[2 * MB_INST];
      float *sh = a, *card = a + MB_INST;
      rect_at(sh, 50, 40, 320, 260, 2, 0.0, 0.0, 0.0, 0, cur_w, cur_h);
      sh[4] = 22.0f; sh[36] = sh[37] = sh[38] = sh[39] = 22.0f;
      sh[7] = 12.0f; sh[11] = 0.3f; sh[12] = 0.0f;
      rect_at(card, 50, 40, 320, 260, 0, 0.98, 0.98, 0.97, 0, cur_w, cur_h);
      card[4] = 22.0f; card[36] = card[37] = card[38] = card[39] = 22.0f;
      card[6] = cases[ci].bw;
      card[12] = 0.2f; card[13] = 0.25f; card[14] = 0.3f; card[15] = cases[ci].ba;
      MBStrip st[MB_STRIPS];
      int ns = mb_bands(a, 0, 2, (float)cur_scale, to, st);
      CHECK(ns > 0);
      long want = 0;
      for (int k = 0; k < ns; k++) want += mb_strip_area(st[k]);
      int nc = mb_bands(a, 1, 2, (float)cur_scale, to, st);
      CHECK(nc > 0);
      long card_px = 0;
      for (int k = 0; k < nc; k++) card_px += mb_strip_area(st[k]);
      want += card_px;
      // (an outer clip cut out, far off the target, on both: the same pixels, neither drawn in strips)
      memcpy(b, a, sizeof b);
      for (int j = 0; j < 2; j++) {
        float *q = b + j * MB_INST;
        q[40] = (float)(lw + 500.0); q[41] = (float)(lh + 500.0);
        q[42] = (float)(lw + 520.0); q[43] = (float)(lh + 520.0);
        q[44] = q[45] = q[46] = q[47] = -4.0f;
      }
      CHECK(mb_bands(b, 0, 2, (float)cur_scale, to, st) == -1 && mb_bands(b, 1, 2, (float)cur_scale, to, st) == -1);
      gl_gpu_stages_enable(1, test_gs_proc);
      double cov[2];
      unsigned char *px[2];
      for (int pass = 0; pass < 2; pass++) {
        glFinish();
        gs_poll();
        gs.cover_u = -1.0;
        gl_present(pass ? b : a, 2, 0.95, 0.95, 0.96);
        cov[pass] = gs.cover_u;
        px[pass] = pixels_of_fb(b_fb);
      }
      glFinish();
      gs_poll();
      double drop[22];
      gl_gpu_stages_take(drop);
      gl_gpu_stages_enable(0, NULL);
      int md = max_pixel_diff(px[0], px[1], b_bytes);
      CHECK(md == 0);
      // (the card counted by its pieces where it is drawn in them, else as its rect: gs_cover_inst)
      double card_whole = 320.0 * 260.0 * sc * sc / 1e6;
      CHECK(cov[0] >= 0.0 && (fabs(cov[0] - (double)want / 1e6) < 1e-9 ||
                              fabs(cov[0] - ((double)(want - card_px) / 1e6 + card_whole)) < 1e-9));
      CHECK(cov[1] > 0.0 && cov[0] < cov[1] * 0.75);
      printf("gles_render: bands_shadow_under_bordered_card %s max_diff=%d cover %.4f -> %.4f Mpx (-%.1f%%)\n",
             cases[ci].name, md, cov[1], cov[0], 100.0 * (1.0 - cov[0] / cov[1]));
      free(px[0]); free(px[1]);
      glDeleteFramebuffers(1, &b_fb);
      glDeleteTextures(1, &b_tex);
    }
    fb_w = save_fb_w; fb_h = save_fb_h; cur_w = save_w; cur_h = save_h; cur_scale = save_sc; target_fb = save_target;
    glBindFramebuffer(GL_FRAMEBUFFER, test_fb);
    CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
    if (failed == f0) printf("gles_render: bands_shadow_under_bordered_card_parity ok\n");
  }

  // A lens (kind 8) wholly outside the one part drawn, bare adaptive words after it (before the next glass) inside it:
  // the lens drawn all the same (it leaves its backdrop's map set, which the words read, as the frame drawn whole has
  // it: apple_render.m's guard, #824), the part the same to the byte as the frame drawn whole.
  SEG(lens_cull) {
    int f0 = failed;
    fb_w = 300;
    fb_h = 600;
    cur_w = 150.0;
    cur_h = 300.0;
    cur_scale = 2.0;
    offscreen = 0;
    target_fb = test_fb;
    canvas_lost();
    glass_forget();
    gl_adaptive_reset();
    gl_set_fixed_dt(1.0 / 60.0);
    {
      unsigned char cover[16 * 16];
      memset(cover, 255, sizeof cover);
      glActiveTexture(GL_TEXTURE0);
      glBindTexture(GL_TEXTURE_2D_ARRAY, atlas);
      gl_atlas_sub(0, 0, 0, 16, 16, cover);
    }
    float sc[(8 + MB_VEIL_MAX) * MB_INST];
    int n = 0;
    rect_at(sc + n++ * MB_INST, 0, 0, 150, 300, 0, 1.0, 1.0, 1.0, 0, 150.0, 300.0);
    rect_at(sc + n++ * MB_INST, 0, 180, 150, 120, 0, 0.96, 0.97, 0.99, 0, 150.0, 300.0);
    // (as many bare words before as there are states to hold them over time: those after the lens read what is
    // behind them each frame, through the backdrop's map)
    for (int i = 0; i < MB_VEIL_MAX; i++) {
      double x = 4.0 + 16.0 * (i % 8), y = 112.0 + 16.0 * (i / 8);
      rect_at(sc + n * MB_INST, x, y, 12, 12, 7, 0.10, 0.10, 0.12, 0, 150.0, 300.0);
      sc[n * MB_INST + 6] = 20.0 + i;
      sc[n * MB_INST + 14] = 16.0;
      sc[n * MB_INST + 15] = 16.0;
      sc[n * MB_INST + 21] = (float)(x + 6.0);
      sc[n * MB_INST + 22] = (float)(y + 6.0);
      sc[n * MB_INST + 23] = -(6.0 * 4096.0 + 6.0);
      n++;
    }
    rect_at(sc + n * MB_INST, 100, 20, 40, 30, 6, 1.0, 1.0, 1.0, -2, 150.0, 300.0);  // a liquid capsule
    sc[n * MB_INST + 4] = 15.0;
    sc[n * MB_INST + 6] = 1.0;
    sc[n * MB_INST + 7] = 2.0;
    sc[n * MB_INST + 11] = 0.404;
    sc[n * MB_INST + 15] = 1.0;
    sc[n * MB_INST + 21] = 4.0;
    n++;
    rect_at(sc + n * MB_INST, 4, 70, 60, 40, 8, 1.0, 1.0, 1.0, 0, 150.0, 300.0);  // a lens, far above the part
    sc[n * MB_INST + 4] = 12.0;
    sc[n * MB_INST + 7] = 3.0;
    sc[n * MB_INST + 11] = 1.0;
    sc[n * MB_INST + 12] = 1.0;
    sc[n * MB_INST + 15] = 1.0;
    n++;
    rect_at(sc + n++ * MB_INST, 14, 80, 20, 20, 0, 0.05, 0.05, 0.05, 0, 150.0, 300.0);  // its child
    rect_at(sc + n * MB_INST, 60, 230, 16, 16, 7, 0.10, 0.10, 0.12, 0, 150.0, 300.0);  // bare adaptive words
    sc[n * MB_INST + 6] = 9.0;
    sc[n * MB_INST + 12] = 0.0;
    sc[n * MB_INST + 13] = 0.0;
    sc[n * MB_INST + 14] = 16.0;
    sc[n * MB_INST + 15] = 16.0;
    sc[n * MB_INST + 21] = 68.0;
    sc[n * MB_INST + 22] = 238.0;
    sc[n * MB_INST + 23] = -(8.0 * 4096.0 + 8.0);
    n++;
    rect_at(sc + n++ * MB_INST, 100, 260, 20, 20, 0, 0.9, 0.1, 0.1, 0, 150.0, 300.0);
    for (int k = 0; k < 4; k++) gl_present(sc, n, 1.0, 1.0, 1.0);
    int same = 1;
    for (int k = 0; k < 3; k++) {
      sc[(n - 1) * MB_INST + 9] = (float)(0.1 + 0.2 * k);
      gl_dirty_add(54, 224, 70, 60);
      gl_present(sc, n, 1.0, 1.0, 1.0);
      CHECK(canvas_ok == 1);
      same &= surface_as_fresh(test_fb);
    }
    CHECK(same);
    gl_set_fixed_dt(0.0);
    CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
    if (failed == f0) printf("gles_render: lens_cull_keeps_adaptive_ink ok\n");
  }

  // chat_scroll_profile: a phone's chat (351 x 805 pt @3x, 1053 x 2415 px; @1x in CI) scrolled whole frame after
  // frame, then still with 3 small parts changed a frame, drawn into a framebuffer of its own and onto the surface
  // itself (framebuffer 0: an RGBA 8888 pbuffer standing in for the window). What each frame costs is printed: the
  // framebuffers bound, blits, target resolves, blurs, completeness checks, draws, programs, and how each render pass
  // begins by its framebuffer (a tiler loads what the attachment held unless the pass begins with a discard or a
  // clear); `frames_hash` hashes each target's frames, so two builds compare to the byte. Locked: framebuffer 0 never
  // checked for completeness frame after frame (the surface's own: told as it is made or resized), the canvas shown
  // onto it without loading it, every capture into lv[0] and every dark glass's peak row begun without a load.
  // gpu_stages (gl_gpu_stages_*): timing a frame's GPU work by stage changes nothing it draws nor any framebuffer bound
  // (the same glBindFramebuffer calls, in the same order, timed or not: no pass split for it), each stage what its
  // framebuffer is, a bounded number of GL calls a frame; a frame needing more queries than it has is not timed.
  SEG(gpu_stages) {
    int f0 = failed;
    int save_fb_w = fb_w, save_fb_h = fb_h, save_off = offscreen;
    double save_w = cur_w, save_h = cur_h, save_sc = cur_scale;
    GLuint save_target = target_fb;
    const int PW = (int)CHAT_W, PH = (int)CHAT_H, FRAMES = 6;
    GLuint own_tex = 0, own_fb = 0;
    glGenTextures(1, &own_tex);
    glBindTexture(GL_TEXTURE_2D, own_tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, PW, PH);
    glGenFramebuffers(1, &own_fb);
    glBindFramebuffer(GL_FRAMEBUFFER, own_fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, own_tex, 0);
    static float sc[CHAT_MAX * MB_INST];
    size_t bytes = (size_t)PW * PH * 4;
    unsigned char *px[2] = {malloc(bytes * FRAMES), malloc(bytes * FRAMES)};
    static unsigned binds[2][8192][2];
    int nbinds[2] = {0, 0};
    long calls_per_timed = 0;
    gl_set_fixed_dt(1.0 / 60.0);
    for (int timed = 0; timed < 2; timed++) {
      offscreen = 0;
      fb_w = PW;
      fb_h = PH;
      cur_w = CHAT_W;
      cur_h = CHAT_H;
      cur_scale = 1.0;
      target_fb = own_fb;
      glass_free();
      gl_adaptive_reset();
      mb_render_trim();
      dirty_told = dirty_whole = dirty_n = 0;
      gl_gpu_stages_enable(timed ? 1 : 0, timed ? test_gs_proc : NULL);
      double dropped[22];
      gl_gpu_stages_take(dropped);
      bind_log_n = 0;
      bind_log_on = 1;
      for (int fi = 0; fi < FRAMES; fi++) {
        // (the chat scrolled with its spoiler's blur layer: every stage but other drawn into)
        int n = chat_scene(sc, 12.0 * fi, 1, 1);
        gl_dirty_add(0, 0, CHAT_W, CHAT_H);
        long c0 = gs.calls;
        gl_present(sc, n, 0.0, 0.0, 0.0);
        if (timed && fi == FRAMES - 1) calls_per_timed = gs.calls - c0;
        glFinish();
        glBindFramebuffer(GL_READ_FRAMEBUFFER, own_fb);
        glReadPixels(0, 0, PW, PH, GL_RGBA, GL_UNSIGNED_BYTE, px[timed] + bytes * fi);
      }
      bind_log_on = 0;
      nbinds[timed] = bind_log_n;
      memcpy(binds[timed], bind_log, sizeof bind_log[0] * (size_t)bind_log_n);
    }
    CHECK(gs.ok == 1);  // (llvmpipe has GL_EXT_disjoint_timer_query)
    CHECK(memcmp(px[0], px[1], bytes * FRAMES) == 0);
    CHECK(nbinds[0] == nbinds[1] && nbinds[0] > 0);
    CHECK(nbinds[0] == nbinds[1] && memcmp(binds[0], binds[1], sizeof binds[0][0] * (size_t)nbinds[0]) == 0);
    // (the results come frames later: one more frame takes them)
    int n = chat_scene(sc, 0.0, 1, 1);
    gl_dirty_add(0, 0, CHAT_W, CHAT_H);
    glFinish();
    gl_present(sc, n, 0.0, 0.0, 0.0);
    double st[22];
    CHECK(gl_gpu_stages_take(st) == 1);
    // (no host's swap said here: that stage unknown, not in the sum)
    CHECK(st[2 + MB_GS_SWAP * 2] == -1.0 && st[3 + MB_GS_SWAP * 2] == -1.0);
    double sum = 0.0;
    for (int k = 0; k < MB_GS_SWAP; k++) sum += st[2 + k * 2];
    printf("gles_render: gpu_stages frames=%.0f every=%.0f main=%.2f capture=%.2f blur=%.2f adaptive=%.2f layer=%.2f other=%.2f "
           "total=%.2f ms, passes=%.0f (most %.0f), GL calls on the last timed frame=%ld\n",
           st[0], st[1], st[2], st[4], st[6], st[8], st[10], st[12], st[16], st[18], st[19], calls_per_timed);
    printf("gles_render: gpu_stages pixels of the surface's pass: glass %.3f Mpx, the rest %.3f Mpx a frame; their CPU "
           "time %.1f us a frame timed\n", st[20] / st[0], st[21] / st[0], gs.cover_ns / 1e3 / (FRAMES + 1));
    // (the pixels the surface's pass drew, summed: glass some, the rest more, each no more a frame than the surface's
    // pixels a few times over)
    CHECK(st[20] > 0.0 && st[21] > st[20] && st[20] / st[0] < (double)PW * PH / 1e6);
    CHECK(st[21] / st[0] < 8.0 * PW * PH / 1e6);
    CHECK(st[0] >= FRAMES - MB_GS_RING && st[1] == 1.0);
    CHECK(st[2] > 0.0 && st[4] > 0.0 && st[6] > 0.0 && st[10] > 0.0);
    CHECK(fabs(sum - st[16]) < 1e-6 && st[17] > 0.0);
    CHECK(st[18] >= st[0] * 4 && st[19] >= 4 && st[19] <= MB_GS_QUERIES);
    // (a begin and an end a pass switched to, an availability and a result read for each later: bounded)
    CHECK(calls_per_timed > 0 && calls_per_timed <= 4 * st[19] + MB_GS_RING + 2);
    // (taken: none since)
    CHECK(gl_gpu_stages_take(st) == 1 && st[0] == 0.0);
    // a frame's GPU time as a benchmark takes it, the frame drawn and finished (bench_gpu --replay's gpu_ms:
    // gl_gpu_stages_take_last_ms): its stages summed, read once; none where the stages are not timed
    {
      int m = chat_scene(sc, 0.0, 1, 1);
      gl_dirty_add(0, 0, CHAT_W, CHAT_H);
      gl_present(sc, m, 0.0, 0.0, 0.0);
      glFinish();
      double last = gl_gpu_stages_take_last_ms();
      printf("gles_render: gpu_stages last frame %.3f ms\n", last);
      CHECK(last > 0.0);
      CHECK(gl_gpu_stages_take_last_ms() == -1.0);
      gl_gpu_stages_take(st);
      gl_gpu_stages_enable(0, NULL);
      gl_dirty_add(0, 0, CHAT_W, CHAT_H);
      gl_present(sc, m, 0.0, 0.0, 0.0);
      glFinish();
      CHECK(gl_gpu_stages_take_last_ms() == -1.0);
      gl_gpu_stages_enable(1, test_gs_proc);
    }
    // a host that says the swap (Android's MBView.finishSwap): what follows the frame's drawing to it a stage of its
    // own, in the sum; one never told swapped (a pause, a surface gone) ended as the next frame begins, not counted,
    // no query begun while another is open (no GL error)
    {
      gl_gpu_stages_enable(1, test_gs_proc);
      gl_gpu_stages_swap_said(1);
      // (what earlier frames left to take, taken first)
      glFinish();
      gs_poll();
      gl_gpu_stages_take(st);
      while (glGetError() != GL_NO_ERROR) {
      }
      for (int fi = 0; fi < 3; fi++) {
        int m = chat_scene(sc, 12.0 * fi, 1, 1);
        gl_dirty_add(0, 0, CHAT_W, CHAT_H);
        gl_present(sc, m, 0.0, 0.0, 0.0);
        CHECK(gs.swap_open);
        gl_gpu_stages_swapped();
        CHECK(!gs.swap_open);
      }
      glFinish();
      gs_poll();
      CHECK(gl_gpu_stages_take(st) == 1 && st[0] == 3.0);
      double with_swap = 0.0;
      for (int k = 0; k < MB_GS_N; k++) with_swap += st[2 + k * 2];
      CHECK(st[2 + MB_GS_SWAP * 2] >= 0.0 && fabs(with_swap - st[16]) < 1e-6);
      CHECK(st[19] <= MB_GS_QUERIES - 1);  // (the passes: the swap's query not one)
      // (the frame before never told swapped)
      int m = chat_scene(sc, 0.0, 1, 1);
      gl_dirty_add(0, 0, CHAT_W, CHAT_H);
      gl_present(sc, m, 0.0, 0.0, 0.0);
      CHECK(gs.swap_open);
      m = chat_scene(sc, 12.0, 1, 1);
      gl_dirty_add(0, 0, CHAT_W, CHAT_H);
      gl_present(sc, m, 0.0, 0.0, 0.0);
      gl_gpu_stages_swapped();
      glFinish();
      gs_poll();
      CHECK(gl_gpu_stages_take(st) == 1 && st[0] == 1.0);
      CHECK(glGetError() == GL_NO_ERROR);
      // (the context made anew with a swap's query open: let go of, never ended)
      gl_present(sc, m, 0.0, 0.0, 0.0);
      CHECK(gs.swap_open);
      mb_gs_end_fn end_was = gs.end;
      gs_lost();
      CHECK(!gs.swap_open);
      gl_gpu_stages_swapped();
      // (this context is not really gone: the query it left open ended by hand, as a context made anew has none)
      end_was(GL_TIME_ELAPSED_EXT);
      CHECK(glGetError() == GL_NO_ERROR);
      gl_gpu_stages_swap_said(0);
      gl_gpu_stages_enable(1, test_gs_proc);
      CHECK(gs_ready());
    }
    // a blur layer's composite counted as itself, never as what the instance buffer held past the frame before; what is
    // drawn inside the layer in its stage (layer), not the surface's, its pixels none of the surface's
    {
      glFinish();
      gs_poll();
      gl_gpu_stages_take(st);
      // (a frame before whose fifth instance, past the next frame's three, covers the whole surface)
      float big[6 * MB_INST];
      for (int k = 0; k < 6; k++) rect_at(big + k * MB_INST, 0, 0, CHAT_W, CHAT_H, 0, 0.2, 0.2, 0.2, 0, CHAT_W, CHAT_H);
      gl_dirty_add(0, 0, CHAT_W, CHAT_H);
      gl_present(big, 6, 0.0, 0.0, 0.0);
      glFinish();
      gs_poll();
      gl_gpu_stages_take(st);
      double surface_px[2], layer_ms[2];
      for (int child = 1; child >= 0; child--) {
        float small[3 * MB_INST];
        int k = 0;
        rect_at(small + k++ * MB_INST, 10, 10, 20, 20, 14, 0, 0, 0, 0, CHAT_W, CHAT_H);
        small[7] = 3.0f;
        if (child) rect_at(small + k++ * MB_INST, 12, 12, 10, 10, 0, 0.9, 0.5, 0.1, 0, CHAT_W, CHAT_H);
        rect_at(small + k++ * MB_INST, 10, 10, 20, 20, 15, 0, 0, 0, 0, CHAT_W, CHAT_H);
        gl_dirty_add(0, 0, CHAT_W, CHAT_H);
        gl_present(small, k, 0.0, 0.0, 0.0);
        glFinish();
        gs_poll();
        CHECK(gl_gpu_stages_take(st) == 1 && st[0] == 1.0);
        surface_px[child] = st[21] * 1e6;
        layer_ms[child] = st[10];
        CHECK(st[20] == 0.0);
      }
      printf("gles_render: gpu_stages a blur layer: layer %.3f ms, the surface's pixels %.0f (its child drawn in it) "
             "%.0f (none)\n", layer_ms[1], surface_px[1], surface_px[0]);
      // (the surface's pass: the layer's composite alone, its 20 x 20 and its blur's reach, the same with the child
      // drawn inside the layer or not; never the frame before's whole surface)
      CHECK(layer_ms[1] > 0.0 && layer_ms[0] > 0.0);
      CHECK(surface_px[1] >= 400.0 && surface_px[1] <= 3000.0);
      CHECK(fabs(surface_px[1] - surface_px[0]) < 0.5);
    }
    // the results taken oldest first: the ring full, only the oldest done, it is taken (and the others left)
    {
      glFinish();
      gs_poll();
      gl_gpu_stages_take(st);
      mb_gs_getuiv_fn was_avail = gs.getuiv;
      mb_gs_getui64v_fn was_result = gs.getui64v;
      gs.getuiv = test_gs_avail;
      gs.getui64v = test_gs_result;
      gs.slot = 2;
      for (int r = 0; r < MB_GS_RING; r++) {
        gs.pending[r] = 1;
        gs.n[r] = 1;
        gs.stage[r][0] = MB_GS_MAIN;
        gs.slot_g[r] = gs.slot_u[r] = 0.0;
      }
      test_gs_done_q = gs.q[2][0];
      gs_poll();
      CHECK(gs.pending[2] == 0 && gs.pending[3] == 1 && gs.pending[0] == 1 && gs.pending[1] == 1);
      CHECK(gl_gpu_stages_take(st) == 1 && st[0] == 1.0 && fabs(st[2] - 1.0) < 1e-9);
      // (a slot of a frame not counted: freed once done, nothing taken of it)
      gs.pending[3] = 2;
      test_gs_done_q = gs.q[3][0];
      gs_poll();
      CHECK(gs.pending[3] == 0 && gl_gpu_stages_take(st) == 1 && st[0] == 0.0);
      // (a pass said to take more than MB_GS_MOST_NS, the driver's UINT64_MAX or a negative read unsigned: that frame
      // let go, its slot freed, nothing of it in the sums nor the worsts, the next frame's counted)
      for (int k = 0; k < 2; k++) {
        test_gs_ns = k == 0 ? UINT64_MAX : MB_GS_MOST_NS + 1;
        gs.pending[0] = 1;
        gs.n[0] = 1;
        gs.stage[0][0] = MB_GS_ADAPTIVE;
        gs.slot = 0;
        test_gs_done_q = gs.q[0][0];
        long absurd_was = gs.absurd;
        gs_poll();
        CHECK(gs.pending[0] == 0 && gs.absurd == absurd_was + 1);
        CHECK(gl_gpu_stages_take(st) == 1 && st[0] == 0.0 && st[2 + MB_GS_ADAPTIVE * 2] == 0.0 &&
              st[3 + MB_GS_ADAPTIVE * 2] == 0.0 && st[16] == 0.0 && st[17] == 0.0 && st[18] == 0.0);
      }
      test_gs_ns = MB_GS_MOST_NS;
      gs.pending[0] = 1;
      test_gs_done_q = gs.q[0][0];
      gs_poll();
      CHECK(gl_gpu_stages_take(st) == 1 && st[0] == 1.0 && fabs(st[2 + MB_GS_ADAPTIVE * 2] - 10000.0) < 1e-6);
      test_gs_ns = 1000000;
      memset(gs.pending, 0, sizeof gs.pending);
      gs.getuiv = was_avail;
      gs.getui64v = was_result;
    }
    // a capsule's shadow (corners 999, blur 6) counted as its quad is grown, 3 blurs and 2 pt round its rect, never as
    // the screen its corners' radius would make it
    {
      int t_was = gs.timing, c_was = gs.cur, b_was = gs.banding, cut_was = cut_on;
      double g_was = gs.cover_g, u_was = gs.cover_u, sc_was = cur_scale;
      int fw_was = fb_w, vh_was = vhp;
      gs.timing = 1;
      gs.cur = MB_GS_MAIN;
      gs.banding = 0;
      cut_on = 0;
      cur_scale = 3.0;
      fb_w = 1053;
      vhp = 2415;
      gs.cover_u = 0.0;
      float sh[MB_INST] = {0};
      sh[0] = 50.0f; sh[1] = 700.0f; sh[2] = 100.0f; sh[3] = 30.0f;
      sh[4] = 999.0f;
      sh[5] = 2.0f;
      sh[7] = 6.0f;
      sh[11] = 0.22f;
      sh[16] = -1e9f; sh[17] = -1e9f; sh[18] = 1e9f; sh[19] = 1e9f;
      gs_cover_inst(sh, 0);
      CHECK(fabs(gs.cover_u - 140.0 * 70.0 * 9.0 / 1e6) < 1e-9);
      gs.timing = t_was; gs.cur = c_was; gs.banding = b_was; cut_on = cut_was;
      gs.cover_g = g_was; gs.cover_u = u_was; cur_scale = sc_was; fb_w = fw_was; vhp = vh_was;
    }
    // a driver whose timer has no bits: not timing, its reading unknown (never 0 ms)
    {
      gl_gpu_stages_enable(1, test_gs_proc_no_bits);
      gs_lost();
      gs_frame_begin();
      CHECK(gs.ok == -1 && !gs.timing && gl_gpu_stages_take(st) == 0);
      gl_gpu_stages_enable(1, test_gs_proc);
      gs_lost();
      CHECK(gs_ready());
    }
    // more passes than its queries: that frame not timed, drawn the same
    {
      int keep_every = gs.every;
      unsigned char *a = malloc(bytes);
      gl_gpu_stages_enable(1, test_gs_proc);
      memset(gs.pending, 0, sizeof gs.pending);
      gs_frame_begin();
      CHECK(gs.timing);
      gs.n[gs.slot] = MB_GS_QUERIES;  // (as if every query were taken already)
      for (int k = 0; k < 3; k++) gl_bind_fb(GL_FRAMEBUFFER, k == 1 ? lv[0].fb : own_fb);
      CHECK(!gs.timing && gs.cur == -1);
      gs_frame_end();
      CHECK(!gs.pending[gs.slot]);
      // (every query taken with none left for the swap: that frame not counted, its slot let be till the GPU is done
      // with it, the next frame in a slot of its own)
      gl_gpu_stages_swap_said(1);
      memset(gs.pending, 0, sizeof gs.pending);
      int was = gs.slot;
      gs_frame_begin();
      CHECK(gs.timing);
      gs.n[gs.slot] = MB_GS_QUERIES;
      gs_frame_end();
      CHECK(!gs.swap_open && gs.pending[was] == 2 && gs.slot == (was + 1) % MB_GS_RING);
      memset(gs.pending, 0, sizeof gs.pending);
      gl_gpu_stages_swap_said(0);
      (void)keep_every;
      free(a);
    }
    // one frame in `every` timed (Android's 16: two in 32), the rest not touched
    {
      gl_gpu_stages_enable(16, test_gs_proc);
      memset(gs.pending, 0, sizeof gs.pending);
      gs.count = 0;
      int timed = 0;
      long c0 = gs.calls;
      int said_timed = 0, said_twice = 0;
      for (int k = 0; k < 32; k++) {
        gs_frame_begin();
        timed += gs.timing;
        gs_frame_end();
        // (whether the frame drawn was timed, said once: a second read says 0)
        said_timed += gl_gpu_stages_timed_last();
        said_twice += gl_gpu_stages_timed_last();
      }
      CHECK(said_timed == 2 && said_twice == 0);
      CHECK(timed == 2 && gs.calls == c0);
    }
    // a benchmark's diagnostics in one (gl_bench_diag_take, mb_render_gpu_diag_take's): the stages as taken, -1 each
    // and [31] 0 where none are timed; surface_part's counts as they stand; lookahead's taken (back to 0); too small an
    // `out` left alone
    {
      memset(gs.pending, 0, sizeof gs.pending);
      gl_gpu_stages_enable(1, test_gs_proc);
      double st[22];
      gl_gpu_stages_take(st);
      gl_surface_part_diag_reset();
      MBGlSurfacePartDiag sp0;
      gl_surface_part_diag_take(&sp0);
      CHECK(sp0.hits == 0 && sp0.misses == 0 && sp0.last_reason == 0 && sp0.last_sub == 0);
      for (int fi = 0; fi < 3; fi++) {
        int m = chat_scene(sc, 12.0 * fi, 1, 1);
        gl_dirty_add(0, 0, CHAT_W, CHAT_H);
        gl_present(sc, m, 0.0, 0.0, 0.0);
      }
      glFinish();
      gs_poll();
      sp_diag.hits = 7;
      sp_diag.misses = 3;
      sp_diag.last_reason = MB_SP_AGE_RANGE;
      sp_diag.last_sub = 5;
      sp_diag.last_age = 2;
      sp_diag.last_shown = 4;
      lookahead_batched = 11;
      lookahead_chained = 6;
      lookahead_chain_runs = 9;
      double d[33];
      for (int k = 0; k < 33; k++) d[k] = 42.0;
      CHECK(gl_bench_diag_take(d, 31) == 0 && d[0] == 42.0 && d[30] == 42.0);
      CHECK(lookahead_batched == 11);
      CHECK(gl_bench_diag_take(d, 32) == 32);
      CHECK(d[31] == 1.0 && d[0] >= 1.0 && d[1] == 1.0 && d[16] > 0.0);
      CHECK(d[2 + MB_GS_SWAP * 2] == -1.0);
      CHECK(d[22] == 7.0 && d[23] == 3.0 && d[24] == MB_SP_AGE_RANGE && d[25] == 5.0 && d[26] == 2.0 && d[27] == 4.0);
      CHECK(d[28] == 11.0 && d[29] == 6.0 && d[30] == 9.0 && d[32] == 42.0);
      CHECK(lookahead_batched == 0 && lookahead_chained == 0 && lookahead_chain_runs == 0);
      // (surface_part's left as they stand: reset only where asked)
      CHECK(sp_diag.hits == 7);
      gl_surface_part_diag_reset();
      CHECK(sp_diag.hits == 0 && sp_diag.misses == 0 && sp_diag.last_shown == 0);
      // (sp_diag_record: a miss, then hits after it: the miss's reason, sub, age and shown kept in last_*, the hits
      // counted and the last one's kept apart; a later miss the newer; hits alone say the last hit)
      sp_diag_record(MB_SP_PRECOND, MB_SP_PRE_SHIFT_WARM | MB_SP_PRE_CANVAS_OK, -1, 0);
      sp_diag_record(MB_SP_HIT, 2u, 1, 3);
      sp_diag_record(MB_SP_HIT, 3u, 2, 4);
      CHECK(sp_diag.hits == 2 && sp_diag.misses == 1);
      CHECK(sp_diag.last_reason == MB_SP_PRECOND && sp_diag.last_sub == 0x18u && sp_diag.last_age == -1 &&
            sp_diag.last_shown == 0);
      {
        MBGlSurfacePartHit lh;
        gl_surface_part_diag_take_hit(&lh);
        CHECK(lh.sub == 3u && lh.age == 2 && lh.shown == 4);
      }
      sp_diag_record(MB_SP_AGE_RANGE, 5u, 5, 2);
      sp_diag_record(MB_SP_HIT, 1u, 1, 3);
      CHECK(sp_diag.hits == 3 && sp_diag.misses == 2);
      CHECK(sp_diag.last_reason == MB_SP_AGE_RANGE && sp_diag.last_sub == 5u && sp_diag.last_age == 5 &&
            sp_diag.last_shown == 2);
      // (misses counted by reason: a hit under none, a reason out of range counted a miss under none and nothing
      // written past the counts; all put back to 0 by gl_surface_part_diag_reset)
      gl_surface_part_diag_reset();
      sp_diag_record(MB_SP_AGE_RANGE, 5u, 5, 4);
      sp_diag_record(MB_SP_AGE_RANGE, 9u, 9, 8);
      sp_diag_record(MB_SP_UNION_AREA, 1u, 3, 8);
      sp_diag_record(MB_SP_PRECOND, MB_SP_PRE_NO_AGE, -1, 0);
      sp_diag_record(MB_SP_HIT, 2u, 2, 8);
      {
        MBGlSurfacePartDiag pd;
        gl_surface_part_diag_take(&pd);
        CHECK(pd.hits == 1 && pd.misses == 4);
        CHECK(pd.miss_by_reason[MB_SP_HIT] == 0 && pd.miss_by_reason[MB_SP_AGE_RANGE] == 2 &&
              pd.miss_by_reason[MB_SP_UNION_AREA] == 1 && pd.miss_by_reason[MB_SP_PRECOND] == 1);
        uint32_t by = 0;
        for (int k = 0; k < 11; k++) by += pd.miss_by_reason[k];
        CHECK(by == pd.misses);
        CHECK(pd.last_reason == MB_SP_PRECOND);
      }
      {
        // (reasons out of range: misses, counted under none, the counts and last_* past them untouched)
        sp_diag_record(-1, 0u, -1, 0);
        sp_diag_record(11, 0u, -1, 0);
        sp_diag_record(1000, 0u, -1, 0);
        CHECK(sp_diag.misses == 7 && sp_diag.hits == 1 && sp_diag.last_reason == 1000);
        uint32_t by = 0;
        for (int k = 0; k < 11; k++) by += sp_diag.miss_by_reason[k];
        CHECK(by == 4 && sp_diag.miss_by_reason[MB_SP_HIT] == 0 && sp_diag.miss_by_reason[MB_SP_UNION_AREA] == 1);
      }
      gl_surface_part_diag_reset();
      {
        MBGlSurfacePartDiag pd;
        gl_surface_part_diag_take(&pd);
        for (int k = 0; k < 11; k++) CHECK(pd.miss_by_reason[k] == 0);
        CHECK(pd.hits == 0 && pd.misses == 0);
      }
      sp_diag_record(MB_SP_HIT, 1u, 1, 2);
      sp_diag_record(MB_SP_HIT, 4u, 2, 3);
      CHECK(sp_diag.hits == 2 && sp_diag.misses == 0);
      CHECK(sp_diag.last_reason == MB_SP_HIT && sp_diag.last_sub == 4u && sp_diag.last_age == 2 && sp_diag.last_shown == 3);
      gl_surface_part_diag_reset();
      {
        MBGlSurfacePartHit lh;
        gl_surface_part_diag_take_hit(&lh);
        CHECK(sp_diag.hits == 0 && lh.sub == 0u && lh.age == 0 && lh.shown == 0);
      }
      int la[3] = {-1, -1, -1};
      gl_lookahead_diag_take(la);
      CHECK(la[0] == 0 && la[1] == 0 && la[2] == 0);
      // (the last frame drawn finished and taken at once, no frame after it: its results polled, not left behind)
      gl_gpu_stages_enable(1, test_gs_proc);
      glFinish();
      gs_poll();
      gl_bench_diag_take(d, 32);
      {
        int m = chat_scene(sc, 0.0, 1, 1);
        gl_dirty_add(0, 0, CHAT_W, CHAT_H);
        gl_present(sc, m, 0.0, 0.0, 0.0);
        glFinish();
        CHECK(gl_bench_diag_take(d, 32) == 32);
        CHECK(d[31] == 1.0 && d[0] == 1.0 && d[16] > 0.0);
      }
      // (the stages not timed: unknown, never 0)
      gl_gpu_stages_enable(0, NULL);
      CHECK(gl_bench_diag_take(d, 32) == 32);
      CHECK(d[31] == 0.0 && d[0] == -1.0 && d[21] == -1.0 && d[22] == 0.0 && d[28] == 0.0);
      memset(gs.pending, 0, sizeof gs.pending);
    }
    CHECK(glGetError() == GL_NO_ERROR);
    gl_set_fixed_dt(0.0);
    gl_gpu_stages_enable(0, NULL);
    glass_free();
    mb_render_trim();
    glDeleteFramebuffers(1, &own_fb);
    glDeleteTextures(1, &own_tex);
    free(px[0]);
    free(px[1]);
    fb_w = save_fb_w; fb_h = save_fb_h; cur_w = save_w; cur_h = save_h; cur_scale = save_sc; target_fb = save_target;
    offscreen = save_off;
    glBindFramebuffer(GL_FRAMEBUFFER, test_fb);
    if (failed == f0) printf("gles_render: gpu_stages ok\n");
  }

  // GLES_CHAT_PROFILE=1: the long run (@3x, light and dark, 24 frames scrolled and 12 still).
  SEG(chat_scroll_profile) {
    int f0 = failed;
    double profile_t0 = now_ms();
    // (the phone's 3x in the long run; 1x in CI, where llvmpipe takes some 20 s for the 3x frames: what is locked
    // holds at either)
    int long_run = getenv("GLES_CHAT_PROFILE") != NULL;
    const double SC = long_run ? 3.0 : 1.0;
    const int PW = (int)(CHAT_W * SC + 0.5), PH = (int)(CHAT_H * SC + 0.5);
    int save_fb_w = fb_w, save_fb_h = fb_h, save_off = offscreen;
    double save_w = cur_w, save_h = cur_h, save_sc = cur_scale;
    GLuint save_target = target_fb;
    const EGLint pb_attrs[] = {EGL_WIDTH, PW, EGL_HEIGHT, PH, EGL_NONE};
    EGLSurface pb = ncfg > 0 ? eglCreatePbufferSurface(dpy, cfg, pb_attrs) : EGL_NO_SURFACE;
    CHECK(pb != EGL_NO_SURFACE);
    if (pb != EGL_NO_SURFACE && eglMakeCurrent(dpy, pb, pb, ctx)) {
      GLuint own_tex = 0, own_fb = 0;
      glGenTextures(1, &own_tex);
      glBindTexture(GL_TEXTURE_2D, own_tex);
      glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, PW, PH);
      glGenFramebuffers(1, &own_fb);
      glBindFramebuffer(GL_FRAMEBUFFER, own_fb);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, own_tex, 0);
      CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
      static float sc[CHAT_MAX * MB_INST];
      // Each scrolling group fills three slots before reusing the oldest.
      const int WARM = 3, SCROLL = long_run ? 24 : 2, PARTS = long_run ? 12 : 2;
      const int FRAMES = WARM + SCROLL + PARTS;
      size_t bytes = (size_t)PW * PH * 4;
      unsigned char **kept = calloc((size_t)FRAMES, sizeof *kept);
      uLongf *kept_n = calloc((size_t)FRAMES, sizeof *kept_n);
      unsigned char *was = malloc(bytes);
      // (GLES_CHAIN_OFF=1: the lookahead chain off, the frames as they were drawn before it, to compare)
      lookahead_chain_off = getenv("GLES_CHAIN_OFF") != NULL;
      const double target_mb = (double)PW * PH * 4 / 1e6;
      gl_set_fixed_dt(1.0 / 60.0);
      // (with the spoiler, a blur layer, and without: a chat or a home page scrolled with nothing but its bars' glass)
      for (int spoiler = 1; spoiler >= 0; spoiler--)
      // (light and dark in the long run; dark alone in CI: it draws all light does, and the dark glass's peak pass)
      for (int dark = long_run ? 0 : 1; dark < 2; dark++) {
        char lab[32];
        snprintf(lab, sizeof lab, "%s%s", dark ? "dark" : "light", spoiler ? "" : " no-spoiler");
        int diff_frames = 0, diff_max = 0;
        long diff_bytes = 0, max_frame_diff_bytes = 0;
        // [0]: a framebuffer of its own (frames kept), [1]: framebuffer 0 (the surface: compared with them)
        for (int t = 0; t < 2; t++) {
          GLuint fb = t == 0 ? own_fb : 0;
          offscreen = 0;
          fb_w = PW;
          fb_h = PH;
          cur_w = CHAT_W;
          cur_h = CHAT_H;
          cur_scale = SC;
          target_fb = fb;
          glass_free();
          gl_adaptive_reset();
          mb_render_trim();
          dirty_told = dirty_whole = dirty_n = 0;
          double bgc = dark ? 0.0 : 1.0;
          uint64_t frames_hash = 1469598103934665603ull;
          chat_stats st_scroll, st_parts;
          int b0 = 0;
          double ms = 0.0, scroll = 0.0;
          for (int fi = 0; fi < FRAMES; fi++) {
            int n = chat_scene(sc, scroll, dark, spoiler);
            if (fi >= WARM + SCROLL) {
              // still: a line of text, the composer's placeholder and the jump icon changed
              float v = (float)(0.2 + 0.05 * (fi % 4));
              float *line = sc + (5 * 5 + 2) * MB_INST;  // (message 5's second line)
              line[8] = v;
              sc[(n - 2) * MB_INST + 9] = v;
              sc[(n - 4) * MB_INST + 10] = v;
              gl_dirty_add(line[0], line[1], line[2], line[3]);
              gl_dirty_add(32, CHAT_H - 76, 140, 14);
              gl_dirty_add(167, CHAT_H - 138, 16, 16);
            } else if (fi >= WARM) {
              // scrolled: what the app says changed is all of it
              gl_dirty_add(0, 0, CHAT_W, CHAT_H);
            }
            if (fi == WARM || fi == WARM + SCROLL) {
              if (fi == WARM + SCROLL) chat_stats_end(&st_scroll, SCROLL, b0, ms);
              chat_stats_begin(fb);
              b0 = blurs_made;
              ms = 0.0;
            }
            // (each frame's passes from the first bind on, as a frame begins with none bound)
            current_draw_fb = (GLuint)-1;
            pass_pending = 0;
            // (GLES_PASS_LOG=1: the first scrolled frame's post passes and blits, each, on framebuffer 0)
            pass_log = getenv("GLES_PASS_LOG") && t == 1 && fi == WARM;
            if (pass_log) printf("gles_render_test: chat_profile %s pass log (scrolled frame):\n", lab);
            int rgb0 = sim_rgb10a2_2d_calls, rgba0 = sim_rgba8_2d_calls;
            int fb0 = fb_status_checks, err0 = gl_error_checks;
            double t0 = now_ms();
            gl_present(sc, n, bgc, bgc, bgc);
            glFinish();
            ms += now_ms() - t0;
            if (!long_run && fi == WARM - 1) {
              printf("gles profile %s %s third frame: rgb10=%d rgba8=%d fb=%d err=%d\n",
                     lab, t ? "fb0" : "fbo", sim_rgb10a2_2d_calls - rgb0, sim_rgba8_2d_calls - rgba0,
                     fb_status_checks - fb0, gl_error_checks - err0);
              CHECK(sim_rgb10a2_2d_calls - rgb0 == 6 && sim_rgba8_2d_calls == rgba0);
              CHECK(fb_status_checks - fb0 == 6 + (t == 0) && gl_error_checks == err0);
            }
            if (fi >= WARM && fi < WARM + SCROLL) {
              CHECK(sim_rgba8_2d_calls == rgba0 && sim_rgb10a2_2d_calls == rgb0);
              CHECK(fb_status_checks - fb0 == (t == 0) && gl_error_checks == err0);
            }
            pass_log = 0;
            int on = pass_ops_on;
            pass_ops_on = 0;
            unsigned char *px = pixels_of_fb(fb);
            uint64_t h = fnv64(px, bytes);
            frames_hash = (frames_hash ^ h) * 1099511628211ull;
            if (t == 0) {
              uLongf zn = compressBound((uLong)bytes);
              kept[fi] = malloc(zn);
              CHECK(compress2(kept[fi], &zn, px, (uLong)bytes, 1) == Z_OK);
              kept_n[fi] = zn;
            } else {
              uLongf un = (uLongf)bytes;
              CHECK(uncompress(was, &un, kept[fi], kept_n[fi]) == Z_OK && un == bytes);
              if (memcmp(was, px, bytes) != 0) {
                diff_frames++;
                long frame_bytes = 0;
                for (size_t q = 0; q < bytes; q++) {
                  int d = abs((int)was[q] - (int)px[q]);
                  if (d) frame_bytes++;
                  if (d > diff_max) diff_max = d;
                }
                diff_bytes += frame_bytes;
                if (frame_bytes > max_frame_diff_bytes) max_frame_diff_bytes = frame_bytes;
              }
              free(kept[fi]);
              kept[fi] = NULL;
            }
            free(px);
            glBindFramebuffer(GL_FRAMEBUFFER, fb);
            pass_ops_on = on;
            if (fi < WARM + SCROLL) scroll += 9.7;
          }
          chat_stats_end(&st_parts, PARTS, b0, ms);
          CHECK(canvas_fb != 0 && canvas_ok == 1);
          CHECK(surface_as_fresh(fb));
          char l[64];
          snprintf(l, sizeof l, "%s scroll %s", lab, t == 0 ? "fbo" : "fb0");
          chat_stats_print(l, &st_scroll, target_mb);
          snprintf(l, sizeof l, "%s 3-rect %s", lab, t == 0 ? "fbo" : "fb0");
          chat_stats_print(l, &st_parts, target_mb);
          printf("gles_render_test: chat_profile %s %s frames=%d frames_hash=%016llx\n", lab, t == 0 ? "fbo" : "fb0",
                 FRAMES, (unsigned long long)frames_hash);
          if (t == 1) {
            // framebuffer 0: never checked for completeness frame after frame; the canvas shown onto it whole without
            // a load
            CHECK(st_scroll.status_checks == 0 && st_parts.status_checks <= 1);  // (1: the canvas made, once)
            CHECK(st_parts.ops[PC_TARGET][PO_LOAD] == 0 && st_parts.ops[PC_TARGET][PO_DISCARD] == PARTS);
          }
          // The lookahead chain: the bars' capsules over the scroll edges' blurs and the composer under the jump
          // capsule captured off target_fb (4 a frame), so a frame scrolled draws target_fb in 2 passes (its one
          // load, after the captures), 3 with the spoiler's blur layer (its own resolve), where it took 5 and 6.
          if (!lookahead_chain_off) {
            CHECK(st_scroll.chained == SCROLL * 4);
            CHECK(st_scroll.ops[PC_TARGET][PO_LOAD] == SCROLL * (spoiler ? 2 : 1));
          }
          // every capture into lv[0] begun without a load (cleared within the capture first: #605's way), but a
          // chain's: its copy blitted in with nothing discarded or cleared first, the glass then drawn over it
          CHECK(st_scroll.ops[PC_LV0][PO_LOAD] == st_scroll.chained &&
                st_parts.ops[PC_LV0][PO_LOAD] == st_parts.chained);
          CHECK(st_scroll.ops[PC_AD_PEAK][PO_LOAD] == 0 && st_parts.ops[PC_AD_PEAK][PO_LOAD] == 0);
        }
        // The same frames on framebuffer 0 as in a framebuffer of its own: llvmpipe draws a pbuffer (B8G8R8A8) and an
        // RGBA8 texture each its own way, at most a step of 1 apart in a few pixels (as before this test was written).
        // Mesa 26.2's llvmpipe also rounds a GL_LINEAR blit's 2 x 2 mean out of a B8G8R8A8 pbuffer a step apart from
        // one out of an RGBA8 texture: a half size progressive blur's capture halved straight off framebuffer 0 (the
        // frames drawn whole, before the canvas) differs by 1 in its bars, up to 0.45% of a frame's bytes (none when
        // the capture is first copied into RGBA8 lv[0], or on Mesa 25.0). So a frame's bytes apart within 1%, all
        // frames' within 2.5%, none by more than 1.
        printf("gles_render_test: chat_profile %s fb0_vs_fbo diff_frames=%d diff_bytes=%ld max_frame_diff_bytes=%ld "
               "max_diff=%d\n", lab, diff_frames, diff_bytes, max_frame_diff_bytes, diff_max);
        CHECK(diff_max <= 1 && max_frame_diff_bytes <= (long)(bytes / 100) && diff_bytes <= (long)(bytes / 40));
      }
      lookahead_chain_off = 0;
      gl_set_fixed_dt(0.0);
      free(was);
      free(kept_n);
      free(kept);
      CHECK(feedback_loops == 0);
      CHECK(glGetError() == GL_NO_ERROR);
      glass_free();
      mb_render_trim();
      glDeleteFramebuffers(1, &own_fb);
      glDeleteTextures(1, &own_tex);
      eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
    }
    if (pb != EGL_NO_SURFACE) eglDestroySurface(dpy, pb);
    fb_w = save_fb_w; fb_h = save_fb_h; cur_w = save_w; cur_h = save_h; cur_scale = save_sc; target_fb = save_target;
    offscreen = save_off;
    glBindFramebuffer(GL_FRAMEBUFFER, test_fb);
    if (failed == f0) printf("gles_render: chat_scroll_profile ok (%.0f ms)\n", now_ms() - profile_t0);
  }


  // under_floor: what is drawn before an opaque rect covering all of a capture (a page's ground over the page under it)
  // is no part of what the capture is of. Changed under such a rect: the capture kept, the frame as drawn cold; not
  // kept where the rect misses a fraction of a pixel of it, where it is drawn into a blur layer, where glass after it
  // shows a capture made before it (one capture id both sides), or where glass after it reaches past it (what a capture
  // is of grows with what it shows: the floor taken again, earlier).
  SEG(under_floor) {
    int f0 = failed;
    double saved_w = cur_w, saved_h = cur_h, saved_sc = cur_scale;
    cur_scale = 2.0;
    cur_w = (double)fb_w / 2.0;
    cur_h = (double)fb_h / 2.0;
    // Drop cross-segment leftover slot textures so warm and cold passes in same_as_cold use identical slot dimensions.
    slots_drop_textures();
    const double W = cur_w, H = cur_h;
    float a[12 * MB_INST];
    int n, blurs;
    // (a) covered: changed under the ground, kept
    n = 0;
    rect_at(a + n++ * MB_INST, 10, 4, 60, 30, 0, 0.9, 0.1, 0.1, 0, W, H);  // what is covered (the page under)
    rect_at(a + n++ * MB_INST, 0, 0, W, H, 0, 0.97, 0.97, 0.98, 0, W, H);  // the page's ground
    rect_at(a + n++ * MB_INST, 20, 10, 50, 12, 0, 0.1, 0.2, 0.6, 0, W, H);
    prog_top_at(a + n++ * MB_INST, 0, W, 40, -1, W, H);
    glass_forget(); canvas_lost();
    gl_present(a, n, 1.0, 1.0, 1.0);
    a[9] = 0.8;
    CHECK(same_as_cold(a, n, &blurs) && blurs == 0);
    under_floor_off = 1;
    glass_forget(); canvas_lost();
    gl_present(a, n, 1.0, 1.0, 1.0);
    a[9] = 0.4;
    CHECK(same_as_cold(a, n, &blurs) && blurs == 1);
    under_floor_off = 0;
    // (b) the ground a quarter of a pixel short of the capture's left edge: blurred anew
    a[1 * MB_INST + 0] = 0.125f;
    glass_forget(); canvas_lost();
    gl_present(a, n, 1.0, 1.0, 1.0);
    a[9] = 0.6;
    CHECK(same_as_cold(a, n, &blurs) && blurs == 1);
    a[1 * MB_INST + 0] = 0.0f;
    // (c) the ground drawn into a blur layer: blurred anew
    {
      float b[12 * MB_INST];
      int m = 0;
      rect_at(b + m++ * MB_INST, 10, 4, 60, 30, 0, 0.9, 0.1, 0.1, 0, W, H);
      rect_at(b + m * MB_INST, 0, 0, W, 60, 14, 0, 0, 0, 0, W, H);
      b[m++ * MB_INST + 7] = 2.0;
      rect_at(b + m++ * MB_INST, 0, 0, W, H, 0, 0.97, 0.97, 0.98, 0, W, H);
      rect_at(b + m++ * MB_INST, 0, 0, W, 60, 15, 0, 0, 0, 0, W, H);
      prog_top_at(b + m++ * MB_INST, 0, W, 40, -1, W, H);
      glass_forget(); canvas_lost();
      gl_present(b, m, 1.0, 1.0, 1.0);
      b[9] = 0.7;
      CHECK(same_as_cold(b, m, &blurs) && blurs == 1);
    }
    // (d) a capture made before the ground shown after it (one capture id both sides): blurred anew
    {
      float b[12 * MB_INST];
      int m = 0;
      rect_at(b + m++ * MB_INST, 10, 4, 60, 30, 0, 0.9, 0.1, 0.1, 0, W, H);
      prog_top_at(b + m++ * MB_INST, 0, W / 2, 40, -1, W, H);
      rect_at(b + m++ * MB_INST, 0, 0, W, H, 0, 0.97, 0.97, 0.98, 0, W, H);
      prog_top_at(b + m++ * MB_INST, W / 2, W, 40, -1, W, H);  // (frosted glass of the same capture further on)
      prog_top_at(b + m++ * MB_INST, 0, W, 50, -2, W, H);
      glass_forget(); canvas_lost();
      gl_present(b, m, 1.0, 1.0, 1.0);
      b[9] = 0.7;
      CHECK(same_as_cold(b, m, &blurs) && blurs >= 2);
    }
    // (e) liquid glass after the ground reaching past what it covers: what the capture is of grows past it, the floor
    // taken again before it: blurred anew
    {
      float b[12 * MB_INST];
      int m = 0;
      rect_at(b + m++ * MB_INST, 10, 44, 60, 30, 0, 0.9, 0.1, 0.1, 0, W, H);  // below the ground's band
      rect_at(b + m++ * MB_INST, 0, 0, W, 40, 0, 0.97, 0.97, 0.98, 0, W, H);  // a ground over the top 40 pt alone
      liquid_at(b + m++ * MB_INST, 20, 26, 60, 24, 12, -1, W, H, 0);          // over its foot and past it
      prog_top_at(b + m++ * MB_INST, 0, W, 36, -2, W, H);
      glass_forget(); canvas_lost();
      gl_present(b, m, 1.0, 1.0, 1.0);
      b[9] = 0.7;
      CHECK(same_as_cold(b, m, &blurs) && blurs == 2);
      // (and with the red rect inside the ground's band and both captures wholly within it: both kept; the soft edge
      // 20 high, its capture reaching 2 blurs (16) past its foot, to 36)
      b[3 * MB_INST + 3] = 20.0f;
      b[3 * MB_INST + 54] = 20.0f;
      b[3 * MB_INST + 55] = 10.0f;
      b[1] = 4.0f;
      b[3] = 12.0f;
      b[2 * MB_INST + 1] = 10.0f;
      b[2 * MB_INST + 3] = 12.0f;
      b[2 * MB_INST + 21] = 2.0f;
      b[2 * MB_INST + 7] = 0.5f;
      glass_forget(); canvas_lost();
      gl_present(b, m, 1.0, 1.0, 1.0);
      b[9] = 0.4;
      CHECK(same_as_cold(b, m, &blurs) && blurs == 0);
    }
    CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
    cur_w = saved_w; cur_h = saved_h; cur_scale = saved_sc;
    glass_forget(); canvas_lost();
    if (failed == f0) printf("gles_render: under_floor ok\n");
  }

  // main_floor: the surface's pass begun at its floor (main_floor_of), what is under it never drawn; on an opaque
  // surface the app has whole, the floor its clear (whole) or each part's (in part). Every frame the same to the byte
  // as drawn with all of it (main_floor_off), and fewer draws, fewer pixels; and none of it where a guard says no:
  // glass (one capture both sides of it), a blur layer, a native view's picture or adaptive ink under it, a floor not
  // whole (short of an edge by a fraction of a pixel, translucent, rounded, bordered, fading), a transparent surface,
  // the app short of the surface (the soft keyboard's part cleared to the ground, never the floor).
  SEG(main_floor) {
    // (run alone, nothing before it has made the two programs a fold needs)
    ensure_prog_rect_impl(0);
    ensure_prog_flat_impl(0);
    int f0 = failed;
    double saved_w = cur_w, saved_h = cur_h, saved_sc = cur_scale;
    int saved_over = over_other;
    cur_scale = 2.0;
    cur_w = (double)fb_w / 2.0;
    cur_h = (double)fb_h / 2.0;
    double W = cur_w, H = cur_h;
    float a[16 * MB_INST], v[16 * MB_INST];
    mf_stats on, off;
    // the window's ground (not the clear's), a page under (a rect, a shadow, a rounded card), the page's ground, what
    // is on it: a rect, frosted glass across the top (capturing the floor), a rounded card
    int n = 0;
    rect_at(a + n++ * MB_INST, 0, 0, W, H, 0, 0.2, 0.3, 0.4, 0, W, H);
    rect_at(a + n++ * MB_INST, 10, 50, 60, 30, 0, 0.9, 0.1, 0.1, 0, W, H);
    rect_at(a + n * MB_INST, 20, 120, 100, 50, 2, 0.0, 0.0, 0.0, 0, W, H);
    a[n * MB_INST + 4] = 10.0f;
    a[n * MB_INST + 7] = 6.0f;
    a[n++ * MB_INST + 11] = 0.3f;
    rect_at(a + n * MB_INST, 16, 200, 110, 60, 0, 1.0, 1.0, 1.0, 0, W, H);
    a[n++ * MB_INST + 4] = 12.0f;
    const int FL = n;
    rect_at(a + n++ * MB_INST, 0, 0, W, H, 0, 0.97, 0.97, 0.98, 0, W, H);
    rect_at(a + n++ * MB_INST, 20, 50, 50, 12, 0, 0.1, 0.2, 0.6, 0, W, H);
    prog_top_at(a + n++ * MB_INST, 0, W, 40, -1, W, H);
    rect_at(a + n * MB_INST, 30, 120, 80, 40, 0, 0.3, 0.7, 0.4, 0, W, H);
    a[n++ * MB_INST + 4] = 8.0f;
    const int N = n;
    // (a) whole: the floor the clear, all before it and it undrawn; fewer draws and pixels
    CHECK(mf_same(a, N, NULL, 0, NULL, 0, 1.0, 1.0, 1.0, &on, &off));
    CHECK(on.passes == 1 && on.folds == 1 && on.skipped == FL + 1);
    CHECK(off.passes == 0 && off.skipped == 0 && off.folds == 0);
    if (on.mpx >= 0.0 && off.mpx >= 0.0) {
      // (the floor and the window's ground the screen each, the page under besides)
      double screen = (double)fb_w * fb_h / 1e6;
      CHECK(off.mpx - on.mpx >= 2.0 * screen - 1e-9);
      printf("gles_render: main_floor whole %.4f -> %.4f Mpx (%d -> %d draws)\n", off.mpx, on.mpx, off.draws, on.draws);
    }
    // (b) in part, two parts at once and one alone: each cleared to the floor, the pass begun after it
    {
      memcpy(v, a, sizeof(float) * MB_INST * N);
      v[(FL + 1) * MB_INST + 8] = 0.8f;
      v[(FL + 3) * MB_INST + 9] = 0.2f;
      const double two[2][4] = {{0, 30, W, 50}, {0, 110, W, 60}};
      CHECK(mf_same(a, N, v, N, two, 2, 1.0, 1.0, 1.0, &on, &off));
      CHECK(on.passes >= 1 && on.folds == on.passes && on.skipped == on.passes * (FL + 1));
      MF_SAID("two parts");
      CHECK(on.draws < off.draws && (on.mpx < 0.0 || on.mpx < off.mpx));
      const double one[1][4] = {{10, 110, 120, 60}};
      CHECK(mf_same(a, N, v, N, one, 1, 1.0, 1.0, 1.0, &on, &off));
      CHECK(on.passes == 1 && on.folds == 1 && on.skipped == FL + 1);
      MF_SAID("one part");
      CHECK(on.draws < off.draws && (on.mpx < 0.0 || on.mpx < off.mpx));
      // (on a transparent surface: begun at the floor, drawn; never a clear of it)
      over_other = 1;
      CHECK(mf_same(a, N, v, N, two, 2, 1.0, 1.0, 1.0, &on, &off));
      CHECK(on.passes >= 1 && on.folds == 0 && on.skipped == on.passes * FL);
      over_other = saved_over;
    }
    // (c) a transparent surface, whole: the pass begun at the floor, drawn, the clear (0, 0, 0, 0)
    over_other = 1;
    CHECK(mf_same(a, N, NULL, 0, NULL, 0, 1.0, 1.0, 1.0, &on, &off));
    CHECK(on.passes == 1 && on.folds == 0 && on.skipped == FL);
    over_other = saved_over;
    // (d) the app short of the surface (the soft keyboard over its foot, vy0 > 0): the floor drawn, the rest of the
    // surface the ground's
    cur_h = (double)fb_h / 2.0 - 20.0;
    {
      double H2 = cur_h;
      memcpy(v, a, sizeof(float) * MB_INST * N);
      v[0 * MB_INST + 3] = (float)H2; v[0 * MB_INST + 19] = (float)H2;
      v[FL * MB_INST + 3] = (float)H2; v[FL * MB_INST + 19] = (float)H2;
      CHECK(gl_view_height() < fb_h);
      CHECK(mf_same(v, N, NULL, 0, NULL, 0, 1.0, 1.0, 1.0, &on, &off));
      CHECK(on.passes == 1 && on.folds == 0 && on.skipped == FL);
      unsigned char *px = mf_frame(v, N, NULL, 0, NULL, 0, 1.0, 1.0, 1.0, 0, &on);
      // (a row of the keyboard's part, GL's way up the first: the ground, white)
      CHECK(px[0] == 255 && px[1] == 255 && px[2] == 255 && px[3] == 255);
      free(px);
      // and in part
      const double one[1][4] = {{0, 100, W, 180}};
      memcpy(v + N * MB_INST, v, sizeof(float) * MB_INST * N);
      v[(N + FL + 1) * MB_INST + 8] = 0.8f;
      CHECK(mf_same(v, N, v + N * MB_INST, N, one, 1, 1.0, 1.0, 1.0, &on, &off));
      CHECK(on.passes == 1 && on.folds == 1 && on.skipped == FL + 1);
      MF_SAID("keyboard, one part");
      CHECK(on.draws < off.draws && (on.mpx < 0.0 || on.mpx < off.mpx));
    }
    cur_h = (double)fb_h / 2.0;
    // (e) guards: the floor a floor no more (the window's ground the only one: it folded, nothing more left undrawn),
    // or what is under it not to be left undrawn
    for (int g = 0; g < 12; g++) {
      memcpy(v, a, sizeof(float) * MB_INST * N);
      int m = N;
      float *fl = v + FL * MB_INST;
      int want_skip = 1;
      switch (g) {
        case 0: fl[0] = 0.25f; break;                                    // a pixel's half short of the left edge
        case 1: fl[11] = 0.9f; break;                                    // translucent
        case 2: fl[4] = 6.0f; break;                                     // rounded
        case 3: fl[6] = 2.0f; fl[12] = 0.9f; fl[13] = 0.1f; fl[14] = 0.1f; fl[15] = 1.0f; break;  // bordered
        case 4: fl[52] = (float)(H - 60.0); fl[53] = 40.0f; break;       // fading at its foot
        case 5: fl[3] = (float)(H - 0.25); break;                        // short of the foot
        case 6:                                                           // glass under it, one capture both sides
          memmove(v + 3 * MB_INST, v + 2 * MB_INST, sizeof(float) * MB_INST * (N - 2));
          prog_top_at(v + 2 * MB_INST, 0, W / 2, 40, -1, W, H);
          m++;
          break;
        case 7:                                                           // in a blur layer
          memmove(v + (FL + 1) * MB_INST, v + FL * MB_INST, sizeof(float) * MB_INST * (N - FL));
          rect_at(v + FL * MB_INST, 0, 0, W, H, 14, 0, 0, 0, 0, W, H);
          v[FL * MB_INST + 7] = 2.0f;
          memmove(v + (FL + 3) * MB_INST, v + (FL + 2) * MB_INST, sizeof(float) * MB_INST * (N - FL - 1));
          rect_at(v + (FL + 2) * MB_INST, 0, 0, W, H, 15, 0, 0, 0, 0, W, H);
          m += 2;
          break;
        case 8:                                                           // a native view's picture under it
          rect_at(v + 1 * MB_INST, 10, 50, 60, 30, 9, 1.0, 1.0, 1.0, 0, W, H);
          break;
        case 9:  // adaptive ink under it, no glass before the floor: left undrawn with what else is under it
          v[1 * MB_INST + 23] = 1.0f; v[1 * MB_INST + 21] = 40.0f; v[1 * MB_INST + 22] = 65.0f;
          want_skip = FL + 1;
          break;
        case 10:  // drawn in a capture's run, its capture's id after the floor too
          v[1 * MB_INST + 20] = -1.0f;
          break;
        case 11:  // a decoded image not there yet (the frame drawn whole again once it is)
          rect_at(v + 1 * MB_INST, 10, 50, 60, 30, 4, 1.0, 1.0, 1.0, 2, W, H);
          v[1 * MB_INST + 14] = 1.0f; v[1 * MB_INST + 15] = 1.0f;
          break;
      }
      long pf0 = panel_floor_folds;
      CHECK(mf_same(v, m, NULL, 0, NULL, 0, 1.0, 1.0, 1.0, &on, &off));
      long pf = panel_floor_folds - pf0;
      if (g == 11) CHECK(on.missing == 1);
      if (g == 0 || g == 2 || g == 3 || g == 5) {
        // Near-fullscreen opaque panels are folded directly into glClearColor with bit-exact parity.
        if (pf != 1 || on.folds != 0 || on.skipped != 0) {
          fprintf(stderr, "gles_render_test: main_floor guard %d: skipped %ld folds %ld panel_folds %ld\n",
                  g, on.skipped, on.folds, pf);
          failed = 1;
        }
        int was_p = panel_floor_off;
        panel_floor_off = 1;
        CHECK(mf_same(v, m, NULL, 0, NULL, 0, 1.0, 1.0, 1.0, &on, &off));
        panel_floor_off = was_p;
      }
      if (on.skipped != want_skip || on.folds != 1) {
        fprintf(stderr, "gles_render_test: main_floor guard %d: skipped %ld folds %ld\n", g, on.skipped, on.folds);
        failed = 1;
      }
    }
    // (g) a floor the ground's own colour within is_redundant_clear_rect's tolerance (left undrawn, the clear the
    // ground's): never folded, the clear the ground's to the bit; and a frame with no room for its instances
    // (sim_inst_storage_fail): cleared to the ground, as without the floor, the frame missing
    {
      memcpy(v, a, sizeof(float) * MB_INST * N);
      v[8] = 0.5000004f; v[9] = 0.5f; v[10] = 0.5f;
      v[FL * MB_INST + 2] = (float)(W - 10.0);  // (the page's ground a floor no more: the window's the frame's)
      CHECK(mf_same(v, N, NULL, 0, NULL, 0, 0.4999996, 0.5, 0.5, &on, &off));
      CHECK(on.passes == 1 && on.folds == 0 && on.skipped == 0);
      mf_fail_upload = 1;
      CHECK(mf_same(a, N, NULL, 0, NULL, 0, 0.0, 0.0, 0.0, &on, &off));
      CHECK(on.missing == 1 && off.missing == 1);
      mf_fail_upload = 0;
    }
    // (h) programs not made: cold, the floor and what is under it drawn by programs made as the frame first needs
    // them, never folded nor left undrawn on the first frame; the UI program, plain rects' and flat bands' known to
    // fail (nothing drawn, the frame missing); plain rects' failing to link as it is made (drawn by the UI program)
    {
      // (more than MB_TINY_FRAME_PIECES: plain rects' program made as the frame first needs it, not on a tiny one)
      float c[20 * MB_INST];
      const int CN = 20;
      rect_at(c, 0, 0, W, H, 0, 0.5000004, 0.5, 0.5, 0, W, H);
      rect_at(c + MB_INST, 20, 30, 40, 20, 0, 0.1, 0.2, 0.6, 0, W, H);
      rect_at(c + 2 * MB_INST, 0, 100, W, H - 100.0, 0, 0.3, 0.6, 0.2, 0, W, H);
      for (int k = 3; k < CN; k++) rect_at(c + k * MB_INST, 4.0 * k, 120, 2, 2, 0, 0.9, 0.9, 0.1, 0, W, H);
      for (int mode = 1; mode <= 3; mode++) {
        mf_progs = mode;
        int f1 = failed;
        CHECK(mf_same(c, CN, NULL, 0, NULL, 0, 0.0, 0.0, 0.0, &on, &off));
        CHECK(on.folds == 0 && on.skipped == 0);
        if (mode == 2) CHECK(on.missing == 1 && off.missing == 1);
        if (mode == 3) CHECK(injected > 0 && on.missing == 0 && off.missing == 0);
        if (failed != f1) fprintf(stderr, "gles_render_test: main_floor programs %d\n", mode);
      }
      mf_progs = 0;
      gl_setup();
      // (made, the next frame folds the dominant panel with bit-exact parity; with panel_floor_off it folds #0)
      long pf0 = panel_floor_folds;
      CHECK(mf_same(c, CN, NULL, 0, NULL, 0, 0.0, 0.0, 0.0, &on, &off));
      CHECK(panel_floor_folds - pf0 == 1 && on.folds == 0 && on.skipped == 0);
      int was_p = panel_floor_off;
      panel_floor_off = 1;
      CHECK(mf_same(c, CN, NULL, 0, NULL, 0, 0.0, 0.0, 0.0, &on, &off));
      panel_floor_off = was_p;
      CHECK(on.folds == 1 && on.skipped == 1);
    }
    // (f) no ground of the window's: glass of one capture both sides of the floor, nothing a floor before it
    {
      memcpy(v, a + MB_INST, sizeof(float) * MB_INST * (N - 1));
      memmove(v + 2 * MB_INST, v + 1 * MB_INST, sizeof(float) * MB_INST * (N - 2));
      prog_top_at(v + 1 * MB_INST, 0, W / 2, 40, -1, W, H);
      CHECK(mf_same(v, N, NULL, 0, NULL, 0, 1.0, 1.0, 1.0, &on, &off));
      CHECK(on.passes == 0 && on.skipped == 0);
    }
    // (i) a page of glass, adaptive ink and words, a blur layer and a lens, covered whole by an opaque rect with glass
    // of its own (a picture viewer over a chat): the floor the cover's, all the page under it never drawn, its glass
    // neither looked up nor captured nor blurred (the pre-scan begins at the floor), the same to the byte
    {
      float cv[40 * MB_INST];
      int cfl = -1;
      int cn = mf_cover_scene(cv, 1, 1.0, 1.0, 0.0, 1, &cfl);
      long g0 = glass_prescan_groups;
      int b0 = blurs_made;
      unsigned char *p_off = mf_frame(cv, cn, NULL, 0, NULL, 0, 1.0, 1.0, 1.0, 1, &off);
      long g_off = glass_prescan_groups - g0;
      int b_off = blurs_made - b0;
      g0 = glass_prescan_groups;
      b0 = blurs_made;
      unsigned char *p_on = mf_frame(cv, cn, NULL, 0, NULL, 0, 1.0, 1.0, 1.0, 0, &on);
      long g_on = glass_prescan_groups - g0;
      int b_on = blurs_made - b0;
      int md = max_pixel_diff(p_off, p_on, (size_t)fb_w * (size_t)fb_h * 4u);
      free(p_off);
      free(p_on);
      printf("gles_render: main_floor covered page: skipped %ld folds %ld, glass groups %ld -> %ld, blurs %d -> %d, "
             "draws %d -> %d, diff %d\n", on.skipped, on.folds, g_off, g_on, b_off, b_on, off.draws, on.draws, md);
      CHECK(md == 0 && on.missing == off.missing);
      CHECK(on.passes == 1 && on.folds == 1 && on.skipped == cfl + 1);
      CHECK(g_off == 4 && g_on == 1 && b_on < b_off && on.draws < off.draws);
      // and in part: the parts cleared to the cover, the page under them never drawn
      const double two[2][4] = {{0, 40, 150, 50}, {0, 200, 150, 60}};
      float vv[40 * MB_INST];
      memcpy(vv, cv, sizeof(float) * MB_INST * (size_t)cn);
      vv[(cn - 1) * MB_INST + 8] = 0.3f;
      CHECK(mf_same(cv, cn, vv, cn, two, 2, 1.0, 1.0, 1.0, &on, &off));
      CHECK(on.passes >= 1 && on.folds == on.passes && on.skipped == on.passes * (cfl + 1));
      MF_SAID("covered page, two parts");
    }
    // (j) what keeps the page drawn: the floor it would be the window's ground (index 0), folded, nothing more undrawn.
    // 0 the cover translucent; 1 its glass sharing a capture of the page's; 2 its glass over the page's adaptive
    // capsule (its states read); 3 ink after the cover, before its glass binds a capture (the page's capture read);
    // 4 the cover in a blur layer; 5 the cover a lens's child; 6 an image under it not there yet; 7 a stream's picture
    // under it
    for (int g = 0; g < 8; g++) {
      float cv[44 * MB_INST];
      int cfl = -1;
      int cn = mf_cover_scene(cv, 1, g == 0 ? 0.99 : 1.0, 1.0, 0.0, 1, &cfl);
      switch (g) {
        case 1: cv[(cfl + 1) * MB_INST + 20] = -62.0f; break;
        case 2: cv[(cfl + 1) * MB_INST + 0] = 10.0f; cv[(cfl + 1) * MB_INST + 1] = 10.0f; break;
        case 3: {
          float *ink = cv + (cfl + 1) * MB_INST;
          memmove(cv + (cfl + 2) * MB_INST, ink, sizeof(float) * MB_INST * (size_t)(cn - cfl - 1));
          rect_at(ink, 60, 120, 16, 16, 0, 0.9, 0.9, 0.9, 0, 150.0, 300.0);
          ink[21] = 68.0f; ink[22] = 128.0f; ink[23] = -12.0f;
          cn++;
          break;
        }
        case 4:
        case 5: {
          memmove(cv + (cfl + 1) * MB_INST, cv + cfl * MB_INST, sizeof(float) * MB_INST * (size_t)(cn - cfl));
          float *h = cv + cfl * MB_INST;
          if (g == 4) {
            rect_at(h, 0, 0, 150, 300, 14, 0, 0, 0, 0, 150.0, 300.0);
            h[7] = 2.0f;
            memmove(cv + (cfl + 3) * MB_INST, cv + (cfl + 2) * MB_INST, sizeof(float) * MB_INST * (size_t)(cn - cfl - 1));
            rect_at(cv + (cfl + 2) * MB_INST, 0, 0, 150, 300, 15, 0, 0, 0, 0, 150.0, 300.0);
            cn += 2;
          } else {
            rect_at(h, 0, 0, 150, 300, 8, 1, 1, 1, 0, 150.0, 300.0);
            h[6] = 1.1f; h[7] = 2.0f; h[12] = 1.0f; h[14] = 4.0f;
            cn++;
          }
          break;
        }
        case 6:
          rect_at(cv + 2 * MB_INST, 10, 50, 60, 30, 4, 1.0, 1.0, 1.0, 2, 150.0, 300.0);
          cv[2 * MB_INST + 14] = 1.0f; cv[2 * MB_INST + 15] = 1.0f;
          break;
        case 7:
          rect_at(cv + 2 * MB_INST, 10, 50, 60, 30, 4, 1.0, 1.0, 1.0, MB_STREAM_TEX + 3, 150.0, 300.0);
          cv[2 * MB_INST + 14] = 1.0f; cv[2 * MB_INST + 15] = 1.0f;
          break;
      }
      int f1 = failed;
      CHECK(mf_same(cv, cn, NULL, 0, NULL, 0, 1.0, 1.0, 1.0, &on, &off));
      CHECK(on.passes == 1 && on.folds == 1 && on.skipped == 1);
      if (g == 6) CHECK(on.missing == 1);
      if (failed != f1)
        fprintf(stderr, "gles_render_test: main_floor cover guard %d: skipped %ld folds %ld\n", g, on.skipped, on.folds);
    }
    // (k) two floors: the later one's glass sharing a capture made between them, the earlier one taken (glass under
    // it too), all before it left undrawn
    {
      float cv[24 * MB_INST];
      int cn = 0;
      rect_at(cv + cn++ * MB_INST, 0, 0, W, H, 0, 0.5, 0.6, 0.7, 0, W, H);
      liquid_at(cv + cn++ * MB_INST, 8, 8, 40, 28, 14, -71, W, H, 0);
      rect_at(cv + cn++ * MB_INST, 20, 14, 16, 16, 0, 0.1, 0.1, 0.1, 0, W, H);
      const int FL1 = cn;
      rect_at(cv + cn++ * MB_INST, 0, 0, W, H, 0, 0.97, 0.97, 0.98, 0, W, H);
      rect_at(cv + cn++ * MB_INST, 10, 60, 120, 40, 0, 0.2, 0.4, 0.8, 0, W, H);
      liquid_at(cv + cn++ * MB_INST, 30, 200, 80, 30, 15, -72, W, H, 0);
      rect_at(cv + cn++ * MB_INST, 0, 0, W, H, 0, 0.0, 0.0, 0.0, 0, W, H);
      liquid_at(cv + cn++ * MB_INST, 30, 240, 80, 30, 15, -72, W, H, 1);
      rect_at(cv + cn++ * MB_INST, 40, 120, 60, 20, 0, 0.9, 0.9, 0.9, 0, W, H);
      for (int i = 0; i < cn; i++)
        if ((int)(cv[i * MB_INST + 5] + 0.5f) == 6) cv[i * MB_INST + 15] = 1.0f;
      CHECK(mf_same(cv, cn, NULL, 0, NULL, 0, 1.0, 1.0, 1.0, &on, &off));
      CHECK(on.passes == 1 && on.folds == 1 && on.skipped == FL1 + 1);
      MF_SAID("two floors, the earlier taken");
    }
    CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
    over_other = saved_over;
    cur_w = saved_w; cur_h = saved_h; cur_scale = saved_sc;
    glass_forget(); canvas_lost();
    if (failed == f0) printf("gles_render: main_floor ok\n");
  }

  // (l) frames on: the page drawn till its adaptive states rest, then (`chg` 1) its ground and rows gone dark for a
  // frame (its capsules' states easing), or (`chg` 2) its first capsule moved 4 pt under the cover as it comes and the
  // cover's capsule light as it (within MB_AD_MATCH_DIST of it: its slot to take, were it not kept), then covered 31
  // frames (their states kept, easing paused: no frame asked for them, none taken by the cover's glass), then shown
  // again as it last was, 61 frames. Every frame as drawn with all of it (main_floor_off) to the byte at the cover's first frame and once the
  // page rests again; at the page's first frame shown again too where nothing changed under the cover (else its
  // capsules ease on from where they were: told)
  // (m, chg 3..5) the same past the window's left edge, part of each still in it (its middle out): 3 the first
  // capsule at x -17 moved to -21 as the cover comes, the cover's capsule light as it at x 20; 4 as 3, the capsule
  // merged (a group of one); 5 the bare words at x -9, 16 pt wide, as the page goes dark (their state easing); 6 the
  // first capsule wholly out of the window, 4 pt past its left edge (within glass_unseen's reach: captured, its state
  // taken), the cover's capsule light at x -8; 7, 8 cold: the page never drawn before the cover (its states none
  // yet: kept empty, made anew once shown), 8 with the capsule merged past the edge at x -22, the cover's at x 20
  // main_floor_shown_a .. _c: (l, m) three cases each (every case begins with glass, canvas and adaptive states
  // forgotten)
  for (int third = 0; third < 3; third++) SEG_AT(SEG_main_floor_shown_a + third) {
    int f0 = failed;
    double saved_w = cur_w, saved_h = cur_h, saved_sc = cur_scale;
    int saved_over = over_other;
    cur_scale = 2.0;
    cur_w = (double)fb_w / 2.0;
    cur_h = (double)fb_h / 2.0;
    mf_atlas_corner_clear();
    for (int chg = 3 * third; chg < 3 * third + 3; chg++) {
      float pg[40 * MB_INST], pg2[40 * MB_INST], cv[40 * MB_INST];
      int cfl = -1, dummy = -1;
      int edge = chg == 3 || chg == 4 || chg == 8, cold = chg == 7 || chg == 8;
      double tint2 = chg == 1 || chg == 5 ? 0.0 : 1.0;
      double dx2 = chg == 2 ? 4.0 : chg == 6 ? -52.0 : chg == 8 ? -30.0 : edge ? -29.0 : 0.0;
      double dx1 = chg == 6 ? -52.0 : chg == 8 ? -30.0 : edge ? -25.0 : 0.0;
      int l_dark = !(chg == 2 || edge || chg == 6 || chg == 7);
      mf_e_merged = chg == 4 || chg == 8;
      mf_l_x = chg == 6 ? -8.0 : edge ? 20.0 : 40.0;
      if (chg == 5) { mf_w_x = -9.0; mf_w_hw = 8.0; }
      int pn = mf_cover_scene(pg, 0, 1.0, 1.0, dx1, l_dark, &dummy);
      // (chg 2: the page as it was the frame before the cover, its capsule moved under it, shown again moved: pg3)
      float pg3[40 * MB_INST];
      int pn2 = mf_cover_scene(pg2, 0, 1.0, tint2, chg == 2 || edge ? dx1 : dx2, l_dark, &dummy);
      int pn3 = mf_cover_scene(pg3, 0, 1.0, tint2, dx2, l_dark, &dummy);
      int cn = mf_cover_scene(cv, 1, 1.0, tint2, dx2, l_dark, &cfl);
      unsigned char *shot[2][3];
      long skipped[2] = {0, 0};
      int settled_under[2] = {0, 0}, kept_under[2] = {0, 0}, settling[2] = {0, 0}, words_paused[2] = {0, 0};
      int was_off = main_floor_off;
      for (int mode = 0; mode < 2; mode++) {
        main_floor_off = mode == 0;
        glass_forget();
        canvas_lost();
        gl_adaptive_reset();
        dirty_told = dirty_whole = dirty_n = 0;
        gl_set_fixed_dt(1.0 / 60.0);
        if (!cold) {
          for (int fi = 0; fi < 60; fi++) gl_present(pg, pn, 1.0, 1.0, 1.0);
          gl_present(pg2, pn2, 1.0, 1.0, 1.0);
        }
        long s0 = main_floor_skipped;
        gl_present(cv, cn, 1.0, 1.0, 1.0);
        shot[mode][0] = pixels_of_fb(target_fb);
        for (int fi = 0; fi < 30; fi++) gl_present(cv, cn, 1.0, 1.0, 1.0);
        skipped[mode] = main_floor_skipped - s0;
        settling[mode] = gl_adaptive_settling();
        // (the bare words' state: easing paused, to ease on once they are drawn again)
        for (int k = 0; k < MB_VEIL_MAX; k++)
          if (veil_slots[k].who == 7.0f) words_paused[mode] = veil_slots[k].settle_left == 0.0 && veil_slots[k].buried;
        // (the page's two capsules' states: kept, and resting)
        const float cxy[2][2] = {{28.0f + (float)dx2, 22.0f}, {121.0f, 22.0f}};
        for (int q = 0; q < 2; q++) {
          for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
            mb_ad_slot *sl = &ad_slots[i];
            if (!sl->active || hypotf(sl->cx - cxy[q][0], sl->cy - cxy[q][1]) > 2.0f) continue;
            kept_under[mode]++;
            settled_under[mode] += sl->settle_left == 0.0;
          }
        }
        gl_present(pg3, pn3, 1.0, 1.0, 1.0);
        shot[mode][1] = pixels_of_fb(target_fb);
        for (int fi = 0; fi < 60; fi++) gl_present(pg3, pn3, 1.0, 1.0, 1.0);
        shot[mode][2] = pixels_of_fb(target_fb);
        CHECK(glGetError() == GL_NO_ERROR);
      }
      main_floor_off = was_off;
      gl_set_fixed_dt(0.0);
      mf_e_merged = 0;
      mf_l_x = 40.0;
      mf_w_x = 60.0;
      mf_w_hw = 15.0;
      int md[3];
      for (int k = 0; k < 3; k++) {
        md[k] = max_pixel_diff(shot[0][k], shot[1][k], (size_t)fb_w * (size_t)fb_h * 4u);
        free(shot[0][k]);
        free(shot[1][k]);
      }
      printf("gles_render: main_floor covered and shown again (%s): skipped %ld -> %ld, states kept %d (resting %d), "
             "diff covered %d, shown again %d, rested %d\n",
             chg == 0 ? "unchanged" : chg == 1 ? "gone dark" : chg == 2 ? "moved 4 pt, cover's glass as light"
             : chg == 3 ? "past the edge, moved" : chg == 4 ? "past the edge, merged, moved"
             : chg == 5 ? "words past the edge" : chg == 6 ? "4 pt out of the window" : chg == 7 ? "cold"
             : "cold, past the edge, merged",
             skipped[0], skipped[1],
             kept_under[1], settled_under[1], md[0], md[1], md[2]);
      CHECK(skipped[0] == 0 && skipped[1] == 31L * (cfl + 1));
      CHECK(kept_under[1] == 2 && settled_under[1] == 2 && !settling[1]);
      CHECK(md[0] == 0 && md[2] == 0);
      // (where what is behind the page's glass or words changed just before the cover, their easing paused under it
      // (no frames asked for what does not show) eases on once shown: a bounded difference at the first frame shown
      // again (32 measured), none once at rest (md[2] above); elsewhere none at all)
      if (chg != 1 && chg != 5) CHECK(md[1] == 0);
      else CHECK(md[1] <= 40);
      if (chg == 1 || chg == 5) CHECK(words_paused[1]);
    }
    CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
    over_other = saved_over;
    cur_w = saved_w; cur_h = saved_h; cur_scale = saved_sc;
    glass_forget(); canvas_lost();
    if (failed == f0) printf("gles_render: main_floor_shown_%c ok\n", 'a' + third);
  }
  // main_floor_order: (n) .. (p)
  SEG(main_floor_order) {
    int f0 = failed;
    double saved_w = cur_w, saved_h = cur_h, saved_sc = cur_scale;
    int saved_over = over_other;
    cur_scale = 2.0;
    cur_w = (double)fb_w / 2.0;
    cur_h = (double)fb_h / 2.0;
    mf_atlas_corner_clear();
    // (n) drawn in part, the floor over the parts alone: a capsule's state and bare words' easing paused only where all
    // of what of them shows is within the parts; one showing past them (drawn there as it was) eases on, never paused
    {
      float cv[40 * MB_INST];
      int cfl = -1;
      int cn = mf_cover_scene(cv, 1, 1.0, 1.0, 0.0, 1, &cfl);
      gl_set_fixed_dt(1.0 / 60.0);
      glass_forget();
      canvas_lost();
      gl_adaptive_reset();
      dirty_told = dirty_whole = dirty_n = 0;
      gl_present(cv, cn, 1.0, 1.0, 1.0);
      gl_set_fixed_dt(0.0);
      // (-62's state, 8..48 x 8..36, and the words', 52..98 x 14..30, as the page draws them: easing)
      float g[MB_INST];
      liquid_at(g, 8, 8, 40, 28, 14, -62, 150.0, 300.0, 0);
      g[15] = 1.0f;
      float wd[MB_INST];
      rect_at(wd, 60, 16, 30, 12, 7, 0.1, 0.1, 0.12, 0, 150.0, 300.0);
      wd[6] = -1.0f; wd[21] = 75.0f; wd[22] = 22.0f; wd[23] = -(23.0f * 4096.0f + 8.0f);
      float fl[2 * MB_INST + MB_INST];
      memcpy(fl, g, sizeof g);
      memcpy(fl + MB_INST, wd, sizeof wd);
      rect_at(fl + 2 * MB_INST, 0, 0, 150, 300, 0, 0, 0, 0, 0, 150.0, 300.0);
      int was_mode = ad_mode;
      ad_mode = 1;
      for (int half = 0; half < 2; half++) {
        memset(ad_slots, 0, sizeof ad_slots);
        memset(veil_slots, 0, sizeof veil_slots);
        ad_slots[0].active = 1; ad_slots[0].cx = 28.0f; ad_slots[0].cy = 22.0f; ad_slots[0].hx = 20.0f;
        ad_slots[0].hy = 14.0f; ad_slots[0].settle_left = 0.3;
        veil_slots[0].who = 7.0f; veil_slots[0].settle_left = 0.3;
        // half 0: the parts reach x 0..40 alone (both show past them); 1: all of the top band (both within)
        const float dep[4] = {0.0f, 0.0f, half ? 150.0f : 40.0f, 40.0f};
        floor_bury(fl, 2, 3, dep, 0, NULL);
        int paused_g = ad_slots[0].settle_left == 0.0 && ad_slots[0].buried;
        int paused_w = veil_slots[0].settle_left == 0.0 && veil_slots[0].buried;
        CHECK(paused_g == half && paused_w == half);
        CHECK(ad_slots[0].seen_serial != ad_frame_serial);
        if (!half) CHECK(ad_slots[0].settle_left == 0.3 && veil_slots[0].settle_left == 0.3);
      }
      // and a capsule wholly within the parts (4..24) whose nearest state (ad_slot_match) is one reaching past them
      // (32..64, another capsule's, beside it): that state eases on, as do the words past the parts
      for (int merged = 0; merged < 2; merged++) {
        float pr[4 * MB_INST];
        liquid_at(pr, 4, 8, 20, 24, 10, -101, 150.0, 300.0, 0);
        liquid_at(pr + MB_INST, 32, 8, 32, 24, 10, -102, 150.0, 300.0, 0);
        pr[15] = pr[MB_INST + 15] = 1.0f;
        pr[23] = pr[MB_INST + 23] = (float)merged;
        float *word = pr + 2 * MB_INST;
        rect_at(word, 32, 14, 32, 12, 7, 0.1, 0.1, 0.12, 0, 150.0, 300.0);
        word[6] = -1.0f; word[21] = 48.0f; word[22] = 20.0f; word[23] = -(16.0f * 4096.0f + 8.0f);
        rect_at(pr + 3 * MB_INST, 0, 0, 40, 40, 0, 0, 0, 0, 0, 150.0, 300.0);
        memset(ad_slots, 0, sizeof ad_slots);
        memset(veil_slots, 0, sizeof veil_slots);
        ad_slots[0].active = 1; ad_slots[0].cx = 48.0f; ad_slots[0].cy = 20.0f; ad_slots[0].hx = 16.0f;
        ad_slots[0].hy = 12.0f; ad_slots[0].settle_left = 0.3;
        veil_slots[0].who = 7.0f; veil_slots[0].settle_left = 0.3;
        const float dep[4] = {0.0f, 0.0f, 40.0f, 40.0f};
        floor_bury(pr, 3, 4, dep, 0, NULL);
        CHECK(ad_slots[0].settle_left == 0.3 && !ad_slots[0].buried && veil_slots[0].settle_left == 0.3 &&
              !veil_slots[0].buried);
      }
      ad_mode = was_mode;
      gl_adaptive_reset();
    }
    // (o) the order states are taken in: what the floor keeps of the glass under it taken after the pre-scan. z 0, 1
    // the page's capsule 4 pt out of the window, the cover's at x -8; 2, 3 as the page is; z 4, 5 the cover alone
    // drawn first (its capsule's state its own, easing as its ground goes from white to black), the page then put
    // under it (its capsule within MB_AD_MATCH_DIST of the cover's: never taking the cover's state); odd z the page's
    // capsule merged. The cover's first frame and the page's shown again the same to the byte as drawn with all of it
    // (mode 0 drawn so, 1 with the floor), as are whether frames are asked for.
    // z 6, 7: page and cover drawn first, the page's capsule dark, then light under the cover. Drawn with all of it,
    // the hidden capsule, shown from its kept capture, takes the cover's capsule's state from it (the nearest of its
    // side of grey) and the cover's capsule starts anew: a jump of what shows for what does not. With the floor the
    // hidden capsule is neither drawn nor captured and takes nothing that shows: the cover's first frame the same to
    // the byte as drawn with all of it with the hidden capsule left dark (mode 2: what shows the same whatever is under
    // the cover), the page under it still left undrawn, its pre-scan the cover's capsule's alone; and once shown again
    // and at rest, the same as drawn with all of it
    for (int z = 0; z < 8; z++) {
      unsigned char *shot[3][3];
      int wake[3] = {0, 0, 0}, modes = z >= 6 ? 3 : 2;
      long skipped = 0, groups = 0;
      int was_off = main_floor_off;
      for (int mode = 0; mode < modes; mode++) {
        float cv[40 * MB_INST];
        int cfl = -1;
        main_floor_off = mode != 1;
        glass_forget();
        canvas_lost();
        gl_adaptive_reset();
        dirty_told = dirty_whole = dirty_n = 0;
        gl_set_fixed_dt(1.0 / 60.0);
        mf_e_merged = z % 2;
        mf_l_x = z < 2 ? -8.0 : 40.0;
        int cn = mf_cover_scene(cv, 1, 1.0, 1.0, z < 2 ? -52.0 : 0.0, 0, &cfl);
        float *top = cv + cfl * MB_INST;
        if (z >= 4) {
          top[8] = top[9] = top[10] = 1.0f;
          if (z >= 6)
            for (int k = 8; k <= 10; k++) cv[8 * MB_INST + k] = 0.16f;
          for (int j = 0; j < 5; j++) gl_present(z >= 6 ? cv : top, z >= 6 ? cn : cn - cfl, 1.0, 1.0, 1.0);
          top[8] = top[9] = top[10] = 0.0f;
          gl_present(z >= 6 ? cv : top, z >= 6 ? cn : cn - cfl, 1.0, 1.0, 1.0);
          if (z >= 6 && mode != 2)
            for (int k = 8; k <= 10; k++) cv[8 * MB_INST + k] = 1.0f;
        }
        long s0 = main_floor_skipped, g0 = glass_prescan_groups;
        gl_present(cv, cn, 1.0, 1.0, 1.0);
        if (mode == 1) {
          skipped = main_floor_skipped - s0;
          groups = glass_prescan_groups - g0;
        }
        shot[mode][0] = pixels_of_fb(target_fb);
        wake[mode] = gl_adaptive_settling();
        gl_present(cv, cfl, 1.0, 1.0, 1.0);
        shot[mode][1] = pixels_of_fb(target_fb);
        for (int j = 0; j < 60; j++) gl_present(cv, cfl, 1.0, 1.0, 1.0);
        shot[mode][2] = pixels_of_fb(target_fb);
        CHECK(glGetError() == GL_NO_ERROR);
      }
      main_floor_off = was_off;
      size_t nb = (size_t)fb_w * (size_t)fb_h * 4u;
      int ref = z >= 6 ? 2 : 0;
      int md0 = max_pixel_diff(shot[ref][0], shot[1][0], nb);
      int md1 = max_pixel_diff(shot[0][1], shot[1][1], nb);
      int md2 = max_pixel_diff(shot[0][2], shot[1][2], nb);
      for (int m = 0; m < modes; m++)
        for (int j = 0; j < 3; j++) free(shot[m][j]);
      int ok = md0 == 0 && md2 == 0 && wake[ref] == wake[1] && skipped > 0 && groups == 1 && (z >= 6 || md1 == 0);
      if (!ok) {
        fprintf(stderr,
                "gles_render_test: main_floor order z%d: diff covered %d, shown again %d, rested %d, asks %d -> %d, "
                "skipped %ld, groups %ld\n",
                z, md0, md1, md2, wake[ref], wake[1], skipped, groups);
        failed = 1;
      }
    }
    mf_e_merged = 0;
    mf_l_x = 40.0;
    gl_set_fixed_dt(0.0);
    gl_adaptive_reset();
    // (p) drawn in part: a state whose box reaches a quarter point past the parts eases on; one on their edge, within
    // them, is paused
    {
      int was_mode = ad_mode;
      ad_mode = 1;
      for (int m = 0; m < 2; m++) {
        float pr[2 * MB_INST];
        const float dep[4] = {0.0f, 0.0f, 40.0f, 40.0f};
        liquid_at(pr, 4, 8, 20, 24, 10, -102, 150.0, 300.0, 0);
        pr[23] = (float)m;
        pr[15] = 1.0f;
        rect_at(pr + MB_INST, 0, 0, 40, 40, 0, 0, 0, 0, 0, 150.0, 300.0);
        memset(ad_slots, 0, sizeof ad_slots);
        mb_ad_slot *sl = ad_slots;
        sl->active = 1; sl->cx = 24.25f; sl->cy = 20.0f; sl->hx = 16.0f; sl->hy = 12.0f; sl->settle_left = 0.3;
        floor_bury(pr, 1, 2, dep, 0, NULL);
        CHECK(sl->settle_left == 0.3 && !sl->buried);
        sl->cx = 24.0f;
        floor_bury(pr, 1, 2, dep, 0, NULL);
        CHECK(sl->settle_left == 0.0 && sl->buried == 1);
      }
      ad_mode = was_mode;
      gl_adaptive_reset();
    }
    CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
    over_other = saved_over;
    cur_w = saved_w; cur_h = saved_h; cur_scale = saved_sc;
    glass_forget(); canvas_lost();
    if (failed == f0) printf("gles_render: main_floor_order ok\n");
  }

  // A shifted hit may keep showing the same capture indefinitely. Move the page, hold it through frame 61, then
  // move the words and the second capsule within the same capture. Kind 6 hits in the pre-scan. Kind 5 is
  // looked up by lookahead when the distant blur misses, then by capture itself on subsequent frames.
  // Return to the original box on frame 103. The same capture now hits without a shift, but the
  // samples moved relative to it again, so both states must ease back.
  SEG(shift_settling) {
    double saved_w = cur_w, saved_h = cur_h, saved_sc = cur_scale;
    cur_scale = 2.0;
    const double W = cur_w = fb_w / cur_scale, H = cur_h = fb_h / cur_scale;
    gl_set_fixed_dt(1.0 / 60.0);
    unsigned char ink[16 * 16];
    memset(ink, 255, sizeof ink);
    glBindTexture(GL_TEXTURE_2D_ARRAY, atlas);
    gl_atlas_sub(0, 0, 0, 16, 16, ink);
    for (int la = 0; la < 2; la++) {
      unsigned char *ref[2];
      for (int off = 1; off >= 0; off--) {
        glass_shift_off = off;
        glass_forget(); canvas_lost(); gl_adaptive_reset();
        int batched = lookahead_batched;
        uint64_t gen = 0;
        for (int frame = 0; frame <= (off ? 61 : 143); frame++) {
          float a[6 * MB_INST];
          int n = 0;
          double y = frame > 0 && frame < 103 ? 104 : 100, rel = frame >= 62 && frame < 103 ? 2 : 0;
          rect_at(a + n++ * MB_INST, 24, y, 88, 28, 0, 0.1, 0.2, 0.6, 0, W, H);
          if (la) {
            rect_at(a + n++ * MB_INST, 40, 240, 30, 20, 0, frame ? 0.3 : 0.1, 0.2, 0.4, 0, W, H);
            float *first = a + n++ * MB_INST;
            rect_at(first, 40, 240, 30, 20, 5, 1, 1, 1, -1, W, H);
            first[6] = 1.6f; first[7] = 6; first[11] = 0.35f;
            float *bar = a + n++ * MB_INST;
            rect_at(bar, 24, y, 88, 28, 5, 1, 1, 1, -2, W, H);
            bar[6] = 1.6f; bar[7] = 6; bar[11] = 0.35f;
          } else {
            liquid_at(a + n++ * MB_INST, 24, y, 40, 28, 14, -2, W, H, 0);
            liquid_at(a + n++ * MB_INST, 72 - rel, y, 40, 28, 14, -2, W, H, 0);
            a[MB_INST + 15] = a[2 * MB_INST + 15] = 1;
          }
          float *w = a + n++ * MB_INST;
          rect_at(w, 36 + rel, y + 6, 16, 16, 7, 0.1, 0.1, 0.12, 0, W, H);
          w[6] = 7; w[14] = w[15] = 16; w[21] = 44 + rel; w[22] = y + 14;
          w[23] = -(8 * 4096 + 8);
          int hits = glass_shift_hits;
          gl_present(a, n, 1, 1, 1);
          if (!frame && la) CHECK(lookahead_batched > batched);
          if (!frame) gen = veil_slots[0].cap_gen;
          int moved = frame == 62 || frame == 103;
          if (!off && (frame == 1 || frame == 61 || moved || frame == 102 || frame == 143)) {
            printf("gles_render: shift_settling la=%d frame=%d hits=%d ad=%.3f veil=%.3f settling=%d\n",
                   la, frame, glass_shift_hits - hits, ad_slots[1].settle_left, veil_slots[0].settle_left,
                   gl_adaptive_settling());
            CHECK(frame < 103 ? glass_shift_hits > hits : glass_shift_hits == hits);
            CHECK(gen && veil_slots[0].who == 7 && veil_slots[0].cap_gen == gen);
            if (!la) CHECK(ad_slots[1].cap_gen == gen);
            CHECK(gl_adaptive_settling() == moved);
            if (moved) {
              CHECK(veil_slots[0].settle_left > 0);
              if (!la) CHECK(ad_slots[1].settle_left > 0);
            }
          }
          if (frame == 1 || frame == 61) {
            int i = frame == 61;
            unsigned char *px = pixels_of_fb(target_fb);
            if (off) ref[i] = px;
            else {
              CHECK(memcmp(ref[i], px, (size_t)fb_w * fb_h * 4) == 0);
              free(ref[i]); free(px);
            }
          }
        }
      }
    }
    mf_atlas_corner_clear();
    gl_set_fixed_dt(0.0);
    cur_w = saved_w; cur_h = saved_h; cur_scale = saved_sc;
    glass_forget(); canvas_lost(); gl_adaptive_reset();
    CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
  }

  // shift_rest_guard: glass moved a fraction of a pixel with all under it shown from its slot while it is off the pixel
  // grid (MB_SHIFT_ANY), never once it comes to rest on whole pixels (its first instance's x and y on the device's
  // pixels: 10 pt at 2x here): there it is blurred anew, the frame as drawn cold.
  SEG(shift_rest_guard) {
    int f0 = failed;
    double saved_w = cur_w, saved_h = cur_h, saved_sc = cur_scale;
    cur_scale = 2.0;
    cur_w = (double)fb_w / 2.0;
    cur_h = (double)fb_h / 2.0;
    const double W = cur_w, H = cur_h;
    float a[6 * MB_INST];
    int n;
    double xs[3] = {10.0, 10.25, 10.0};
    int hits[3], blurs[3];
    glass_forget(); canvas_lost();
    for (int k = 0; k < 3; k++) {
      double x = xs[k];
      n = 0;
      rect_at(a + n++ * MB_INST, x, 0, W, H, 0, 0.97, 0.97, 0.98, 0, W, H);
      rect_at(a + n++ * MB_INST, x + 20, 10, 50, 12, 0, 0.1, 0.2, 0.6, 0, W, H);
      rect_at(a + n++ * MB_INST, x + 30, 26, 70, 6, 0, 0.8, 0.3, 0.1, 0, W, H);
      prog_top_at(a + n++ * MB_INST, x, W, 40, -1, W, H);
      a[(n - 1) * MB_INST + 2] = (float)(W - 10.0);
      for (int i = 0; i < n; i++) a[i * MB_INST + 16] = (float)x;
      int h0 = glass_shift_hits, b0 = blurs_made;
      if (k == 2) {
        // (the slot made at x = 10 gone, the one at 10.25 left: what the glass come back to rest could be shown from)
        for (int i = 0; i < MB_GLASS_SLOTS; i++)
          if (slots[i].valid && slots[i].ginst[0] == 10.0f) slots[i].valid = 0;
        int b;
        CHECK(same_as_cold(a, n, &b));
        hits[k] = glass_shift_hits - h0;
        blurs[k] = b;
      } else {
        // (at 10.25, half a pixel off the grid: shown from the slot made at 10; then made anew there too, a slot of its
        // own)
        gl_present(a, n, 1.0, 1.0, 1.0);
        hits[k] = glass_shift_hits - h0;
        blurs[k] = blurs_made - b0;
        if (k == 1) {
          glass_shift_off = 1;
          gl_present(a, n, 1.0, 1.0, 1.0);
          glass_shift_off = 0;
        }
      }
    }
    // (back at 10, the slot at 10.25 alone: not shown from it, blurred anew)
    CHECK(blurs[0] == 1 && hits[1] == 1 && blurs[1] == 0 && hits[2] == 0 && blurs[2] == 1);
    CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
    cur_w = saved_w; cur_h = saved_h; cur_scale = saved_sc;
    glass_forget(); canvas_lost();
    if (failed == f0) printf("gles_render: shift_rest_guard ok\n");
  }

  // shift_adversarial: a page moved a fraction of a pixel (all of it but one thing in each variant) shown from the slot
  // made where it was only where everything under its glass moved with it: a fade's start, adaptive ink's sampling
  // point, an outer clip cut out, a turned instance's own clip, a smooth corner reaching in, a picture in perspective
  // (kind 17) each keep it from being; the frame as drawn cold. And the floor not taken where adaptive ink after it can
  // be inked by glass before it.
  SEG(shift_adversarial) {
    int f0 = failed;
    double saved_w = cur_w, saved_h = cur_h, saved_sc = cur_scale;
    cur_scale = 2.0;
    cur_w = (double)fb_w / 2.0;
    cur_h = (double)fb_h / 2.0;
    const double W = cur_w, H = cur_h;
    float a[8 * MB_INST];
    for (int v = 0; v < SHV_N; v++) {
      glass_forget(); canvas_lost();
      int n = shift_variant_scene(a, 10.0, 4.0, v, W, H);
      gl_present(a, n, 1.0, 1.0, 1.0);
      n = shift_variant_scene(a, 10.25, 4.5, v, W, H);
      int h0 = glass_shift_hits, b;
      int same = same_as_cold(a, n, &b);
      int hits = glass_shift_hits - h0;
      if (v == SHV_NONE) {
        CHECK(hits == 1 && b == 0);
      } else {
        CHECK(hits == 0 && b == 1);
        CHECK(same);
      }
      if (failed != f0) fprintf(stderr, "gles_render_test: shift_adversarial variant %d hits=%d blurs=%d\n", v, hits, b);
    }
    // (glass, then the floor, then adaptive ink, then glass: what is under the floor changed, both blurred anew)
    {
      int n = 0;
      rect_at(a + n++ * MB_INST, 10, 4, 60, 30, 0, 0.9, 0.1, 0.1, 0, W, H);
      liquid_at(a + n++ * MB_INST, 20, 6, 60, 24, 12, -1, W, H, 0);
      rect_at(a + n++ * MB_INST, 0, 0, W, H, 0, 0.97, 0.97, 0.98, 0, W, H);
      rect_at(a + n * MB_INST, 30, 12, 16, 16, 7, 0.10, 0.10, 0.12, 0, W, H);
      a[n * MB_INST + 6] = 9.0f;
      a[n * MB_INST + 14] = 16.0f;
      a[n * MB_INST + 15] = 16.0f;
      a[n * MB_INST + 21] = 38.0f;
      a[n * MB_INST + 22] = 20.0f;
      a[n * MB_INST + 23] = -(8.0f * 4096.0f + 8.0f);
      n++;
      prog_top_at(a + n++ * MB_INST, 0, W, 40, -2, W, H);
      glass_forget(); canvas_lost();
      gl_present(a, n, 1.0, 1.0, 1.0);
      a[9] = 0.7f;
      int b;
      CHECK(same_as_cold(a, n, &b) && b == 2);
    }
    CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
    cur_w = saved_w; cur_h = saved_h; cur_scale = saved_sc;
    glass_forget(); canvas_lost();
    if (failed == f0) printf("gles_render: shift_adversarial ok\n");
  }

  // blur_fused: the passes modes 7 and 8 save (two halvings at once where the level between is read by nothing else:
  // dual_scale's lv[2], a blur of k >= 2's lv[1]; a progressive level's Gaussian both ways in one pass, by bilinear pairs
  // on a small level, as a 7 x 7 in 4 x 4 looks on a large one) drawing within a unit of what the passes before them do
  // (their levels between stored at 10 bits, these not), each kind of capture over stripes of every colour, fewer
  // passes each.
  SEG(blur_fused) {
    int f0 = failed;
    double saved_w = cur_w, saved_h = cur_h, saved_sc = cur_scale;
    cur_scale = 2.0;
    cur_w = (double)fb_w / 2.0;
    cur_h = (double)fb_h / 2.0;
    const double W = cur_w, H = cur_h;
    float a[80 * MB_INST];
    const char *names[5] = {"card k=3", "dual k=1", "progressive", "progressive whole", "progressive far"};
    for (int v = 0; v < 5; v++) {
      int n = 0;
      rect_at(a + n++ * MB_INST, 0, 0, W, H, 0, 0.97, 0.96, 0.94, 0, W, H);
      for (int i = 0; i < 60; i++) {
        double y = i * 5.0, hue = i * 0.37;
        rect_at(a + n++ * MB_INST, (i % 3) * 9.0, y, W - (i % 5) * 13.0, 2.5, 0, 0.5 + 0.5 * sin(hue),
                0.5 + 0.5 * sin(hue + 2.1), 0.5 + 0.5 * sin(hue + 4.2), 0, W, H);
      }
      float *g = a + n * MB_INST;
      if (v == 0) {
        // (a card of dense glass, as a sheet's: blurred far, halved three times)
        rect_at(g, 12, 80, W - 24, 90, 6, 0.992, 0.988, 0.992, -1, W, H);
        g[4] = 26.0f; g[6] = 1.0f; g[7] = 14.0f; g[11] = 0.8f; g[21] = 20.0f;
      } else if (v == 1) {
        liquid_at(g, 20, 120, 90, 32, 16, -1, W, H, 0);
      } else {
        prog_top_at(g, 0, W, v == 2 ? 40 : v == 3 ? H : 60, -1, W, H);
        // (blurred far: its last levels' deviation past what one pass takes, those in two passes as before)
        if (v == 4) g[7] = 40.0f;
      }
      n++;
      mode7_sg_max = 0.0f;
      unsigned char *px[2];
      int draws[2], blurs[2];
      gl_set_fixed_dt(1.0 / 60.0);
      for (int off = 1; off >= 0; off--) {
        glass_forget(); canvas_lost();
        blur_fused_off = off;
        int d0 = plain_draws, b0 = blurs_made;
        gl_present(a, n, 1.0, 1.0, 1.0);
        draws[off] = plain_draws - d0;
        blurs[off] = blurs_made - b0;
        px[off] = pixels_of_fb(target_fb);
      }
      gl_set_fixed_dt(0.0);
      blur_fused_off = 0;
      int md = max_pixel_diff(px[0], px[1], (size_t)fb_w * (size_t)fb_h * 4u);
      CHECK(blurs[0] == 1 && blurs[1] == 1);
      CHECK(md <= 1);
      // (card: 1 pass fewer; dual: 1; progressive: a pass a level of k = 3 (3), the whole one's first level a 7 x 7;
      // blurred far: fewer, never a pass of mode 7 past MB_BLUR_2D_SG)
      int want = v == 0 ? 1 : v == 1 ? 1 : 3;
      if (v == 4) CHECK(draws[1] - draws[0] >= 1 && draws[1] - draws[0] < 3);
      else CHECK(draws[1] - draws[0] == want);
      CHECK(mode7_sg_max <= MB_BLUR_2D_SG);
      printf("gles_render: blur_fused %s max_diff=%d post passes %d -> %d\n", names[v], md, draws[1], draws[0]);
      free(px[0]);
      free(px[1]);
    }
    CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
    cur_w = saved_w; cur_h = saved_h; cur_scale = saved_sc;
    glass_forget(); canvas_lost();
    if (failed == f0) printf("gles_render: blur_fused ok\n");
  }

  // prog_half: a progressive blur kept half size (Grab.half: no whole size copy, the capture halved straight off the
  // surface by linear blits into a box, mode 4 at half size from the box and lv[1] down, what is sharper than the box
  // the surface beneath, lifted into it by the frosted program) against it kept whole size as before (prog_half_off),
  // at 3x (a phone's 1053 x 600 where its pictures are written): a top and a bottom bar of blur 8.5 (25.5 px, 3
  // levels) over words, bubbles, hairlines, a picture and, to measure, fine vertical stripes. Each drawn both ways: the
  // passes and the pixels they write, the blur's size in its slot, and how evenly the blur grows down each bar (by
  // rows: the mean step between neighbouring pixels, the largest change of it from a row to the next, no larger than
  // whole size's). Then a blur too small to halve (k 0) is whole size and the same to the byte both ways; over a
  // surface that is not opaque (over_other) the glass's alpha rises from 0 at the cut no less evenly than whole size's;
  // the post program's fallback halves the same from the surface as from a chain's copy; and glass with a rim lit is
  // kept whole size, the same to the byte both ways.
  // (GLES_PROG_HALF_DUMP=dir: each frame's pixels written there, bottom row first, RGBA)
  // A soft scroll edge in a sheet cut round (its clip's corners 38) over a dim ground: its blur takes in nothing of
  // the dim around the sheet (its capture's pixels outside the cut taken from inside it, contained.h; whole size,
  // never halved), its corners as light as its middle, and still the blue below the edge it fades at (its capture
  // reaching 2 blurs past it).
  SEG(soft_edge_cut_round) {
    int f0 = failed;
    int saved_fw = fb_w, saved_fh = fb_h;
    double saved_w = cur_w, saved_h = cur_h, saved_sc = cur_scale;
    GLuint saved_tfb = target_fb;
    fb_w = 800;
    fb_h = 600;
    cur_scale = 2.0;
    cur_w = 400.0;
    cur_h = 300.0;
    GLuint s_tex = 0, s_fb = 0;
    glGenTextures(1, &s_tex);
    glBindTexture(GL_TEXTURE_2D, s_tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
    glGenFramebuffers(1, &s_fb);
    glBindFramebuffer(GL_FRAMEBUFFER, s_fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_tex, 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    target_fb = s_fb;
    float a[4 * MB_INST];
    rect_at(a, 0, 0, 400, 300, 0, 0.3, 0.3, 0.3, 0, 400, 300);
    float *sh = a + MB_INST;
    rect_at(sh, 20, 20, 360, 280, 0, 0.96, 0.96, 0.96, 0, 400, 300);
    sh[36] = sh[37] = 38.0f;
    float *bub = a + 2 * MB_INST;
    rect_at(bub, 150, 100, 100, 40, 0, 0.2, 0.4, 1.0, 0, 400, 300);
    float *g = a + 3 * MB_INST;
    rect_at(g, 20, 20, 360, 80, 5, 1, 1, 1, -1, 400, 300);
    g[6] = 1.0f; g[7] = 32.0f; g[11] = 0.0f; g[15] = 1.0f; g[22] = -1.0f; g[54] = 100.0f; g[55] = 50.0f;
    g[16] = 20.0f; g[17] = 20.0f; g[18] = 380.0f; g[19] = 300.0f;
    g[24] = g[25] = 38.0f;
    g[60] = 20.0f; g[61] = 20.0f; g[62] = 380.0f; g[63] = 300.0f;
    glass_forget();
    canvas_lost();
    gl_present(a, 4, 1.0, 1.0, 1.0);
    unsigned char *px = pixels_of_fb(target_fb);
    // (GL's rows from the foot)
#define CUT_PX(x, y) (px + ((size_t)(fb_h - 1 - (int)((y) * 2.0)) * (size_t)fb_w + (size_t)((x) * 2.0)) * 4)
    const unsigned char *corner = CUT_PX(38, 36), *middle = CUT_PX(100, 36), *halo = CUT_PX(200, 60);
#undef CUT_PX
    printf("gles_render: soft_edge_cut_round corner %d/%d/%d middle %d/%d/%d halo B-R %d\n", corner[0], corner[1],
           corner[2], middle[0], middle[1], middle[2], (int)halo[2] - (int)halo[0]);
    CHECK(abs((int)corner[0] - (int)middle[0]) <= 1 && abs((int)corner[1] - (int)middle[1]) <= 1 &&
          abs((int)corner[2] - (int)middle[2]) <= 1);
    CHECK((int)halo[2] - (int)halo[0] >= 4);
    free(px);
    glDeleteFramebuffers(1, &s_fb);
    glDeleteTextures(1, &s_tex);
    target_fb = saved_tfb;
    fb_w = saved_fw; fb_h = saved_fh;
    cur_w = saved_w; cur_h = saved_h; cur_scale = saved_sc;
    glBindFramebuffer(GL_FRAMEBUFFER, target_fb);
    glass_forget();
    canvas_lost();
    CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
    if (failed == f0) printf("gles_render: soft_edge_cut_round ok\n");
  }

  SEG(prog_half) {
    int f0 = failed;
    int saved_fw = fb_w, saved_fh = fb_h;
    double saved_w = cur_w, saved_h = cur_h, saved_sc = cur_scale;
    GLuint saved_tfb = target_fb;
    // (a phone's 1053 x 600 with bars of 100 and 80 pt where its pictures are written, GLES_PROG_HALF_DUMP; else, to
    // keep llvmpipe's time down, 453 x 300 with bars of 40 pt: still 3x, blur 8.5, k 3, odd wide)
    const int dump = getenv("GLES_PROG_HALF_DUMP") != NULL;
    const int PW = dump ? 1053 : 453, PH = dump ? 600 : 300;
    fb_w = PW;
    fb_h = PH;
    cur_scale = 3.0;
    cur_w = PW / 3.0;
    cur_h = PH / 3.0;
    const double W = cur_w, H = cur_h;
    GLuint ph_tex = 0, ph_fb = 0;
    glGenTextures(1, &ph_tex);
    glBindTexture(GL_TEXTURE_2D, ph_tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, fb_w, fb_h);
    glGenFramebuffers(1, &ph_fb);
    glBindFramebuffer(GL_FRAMEBUFFER, ph_fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ph_tex, 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    target_fb = ph_fb;
    static float a[1400 * MB_INST];
    const char *names[2] = {"chat", "stripes"};
    const double TOP = dump ? 100.0 : 40.0, BOT = dump ? 80.0 : 40.0;
    for (int v = 0; v < 2; v++) {
      int n = 0;
      rect_at(a + n++ * MB_INST, 0, 0, W, H, 0, 0.98, 0.98, 0.99, 0, W, H);
      if (v == 0) {
        // a chat: lines of words (dark blocks a glyph's height), bubbles, hairlines, a picture of coloured tiles
        for (int line = 0; line < 22; line++) {
          double y = 4.0 + line * 9.0;
          int bubble = line % 5 == 2;
          if (bubble) {
            double bx = line % 2 ? 140.0 : 12.0;
            float *b = a + n++ * MB_INST;
            rect_at(b, bx, y - 2.0, 190, 16, 0, line % 2 ? 0.20 : 0.90, line % 2 ? 0.48 : 0.30, line % 2 ? 0.98 : 0.38,
                    0, W, H);
            for (int c = 0; c < 4; c++) b[24 + c] = 8.0f;
          }
          double x = bubble ? (line % 2 ? 150.0 : 22.0) : 10.0;
          double xe = bubble ? x + 170.0 : W - 10.0;
          unsigned seed = (unsigned)line * 2654435761u;
          while (x < xe && n < 1300) {
            seed = seed * 1103515245u + 12345u;
            double ww = 1.0 + (double)((seed >> 16) % 7);
            if (x + ww > xe) break;
            double ink = bubble ? 1.0 : 0.08;
            rect_at(a + n++ * MB_INST, x, y + ((seed >> 8) % 2), ww, 4.0 + ((seed >> 4) % 2), 0, ink, ink, ink, 0, W, H);
            x += ww + ((seed >> 20) % 5 == 0 ? 3.0 : 0.7);
          }
          // a hairline under every other line: a device pixel
          if (line % 2 == 1) rect_at(a + n++ * MB_INST, 0, y + 7.6, W, 1.0 / 3.0, 0, 0.55, 0.55, 0.58, 0, W, H);
        }
        for (int ty = 0; ty < 8; ty++)
          for (int tx = 0; tx < 8; tx++) {
            double hue = (tx * 8 + ty) * 0.41;
            rect_at(a + n++ * MB_INST, 250 + tx * 10.0, 120 + ty * 10.0, 10, 10, 0, 0.5 + 0.5 * sin(hue),
                    0.5 + 0.5 * sin(hue + 2.1), 0.5 + 0.5 * sin(hue + 4.2), 0, W, H);
          }
      } else {
        // stripes a device pixel wide, every third, of each shade: the same in every row
        for (int i = 0; i * 3 < PW && n < 1300; i++) {
          double c = (i % 4) * 0.25;
          rect_at(a + n++ * MB_INST, i / 1.0, 0, 1.0 / 3.0, H, 0, c, 0.2 + 0.6 * (i % 2), 1.0 - c, 0, W, H);
        }
      }
      // the bars: blur 8.5 (25.5 px at 3x: k 3), the top one fading out over its lower half, the bottom one in over
      // its upper half
      float *g = a + n++ * MB_INST;
      prog_top_at(g, 0, W, TOP, -1, W, H);
      g[7] = 8.5f;
      g = a + n++ * MB_INST;
      rect_at(g, 0, H - BOT, W, BOT, 5, 0.95, 0.95, 0.96, -2, W, H);
      g[6] = 1.08f; g[7] = 8.5f; g[11] = 0.2f; g[15] = 1.0f; g[22] = -1.0f;
      g[16] = 0.0f; g[17] = (float)(H - BOT); g[18] = (float)W; g[19] = (float)H;
      g[52] = (float)(H - BOT); g[53] = (float)(BOT / 2.0);
      unsigned char *px[2];
      int draws[2], blits[2], blurs[2];
      double post_px[2];
      int slot_w[2] = {0, 0}, slot_h[2] = {0, 0};
      gl_set_fixed_dt(1.0 / 60.0);
      for (int off = 1; off >= 0; off--) {
        glass_forget();
        canvas_lost();
        prog_half_off = off;
        int d0 = plain_draws, b0 = fb_blits, m0 = blurs_made;
        pass_ops_on = 1;
        memset(pass_px, 0, sizeof pass_px);
        gl_present(a, n, 0.98, 0.98, 0.99);
        pass_ops_on = 0;
        post_px[off] = pass_px[PC_SLOT] + pass_px[PC_LV] + pass_px[PC_LV0];
        draws[off] = plain_draws - d0;
        blits[off] = fb_blits - b0;
        blurs[off] = blurs_made - m0;
        px[off] = pixels_of_fb(target_fb);
        // (the larger bar's blur as its slot holds it: the slot's texture may be a larger one reused)
        for (int i = 0; i < MB_GLASS_SLOTS; i++) {
          const Grab *gs = &slots[i].grab;
          if (!slots[i].valid || !slots[i].bt || !gs->progressive || gs->half != !off) continue;
          int lw[4], lh[4];
          grab_levels(gs, lw, lh);
          int sk = grab_slot_k(gs);
          if (lw[sk] * lh[sk] > slot_w[off] * slot_h[off]) {
            slot_w[off] = lw[sk];
            slot_h[off] = lh[sk];
          }
        }
        if (dump) {
          char fn[512];
          snprintf(fn, sizeof fn, "%s/prog_half_%s_%s_%dx%d.rgba", getenv("GLES_PROG_HALF_DUMP"), names[v],
                   off ? "before" : "after", PW, PH);
          FILE *fo = fopen(fn, "wb");
          if (fo) {
            fwrite(px[off], 1, (size_t)PW * PH * 4, fo);
            fclose(fo);
          }
        }
      }
      gl_set_fixed_dt(0.0);
      prog_half_off = 0;
      CHECK(blurs[0] == 2 && blurs[1] == 2);
      // (half: a pass fewer (the first halving a blit), the blur a quarter the size, the passes' pixels down)
      CHECK(draws[0] < draws[1]);
      CHECK(slot_w[0] > 0 && slot_w[0] * 2 >= slot_w[1] && slot_w[0] * 2 <= slot_w[1] + 1);
      CHECK(slot_h[0] * 2 >= slot_h[1] && slot_h[0] * 2 <= slot_h[1] + 1);
      CHECK(post_px[0] * 2.0 < post_px[1]);
      double step_max[2] = {0, 0}, curve_max[2] = {0, 0};
      for (int off = 0; off < 2; off++) {
        double prev = -1.0, prev_d = 0.0;
        for (int y = 0; y < PH; y++) {
          const unsigned char *row = px[off] + (size_t)y * PW * 4;
          double e = 0.0;
          for (int x = 0; x + 1 < PW; x++) {
            double l0 = 0.2126 * row[x * 4] + 0.7152 * row[x * 4 + 1] + 0.0722 * row[x * 4 + 2];
            double l1 = 0.2126 * row[x * 4 + 4] + 0.7152 * row[x * 4 + 5] + 0.0722 * row[x * 4 + 6];
            e += fabs(l1 - l0);
          }
          e /= (double)(PW - 1);
          if (prev >= 0.0) {
            double d = e - prev;
            if (fabs(d) > step_max[off]) step_max[off] = fabs(d);
            if (y > 1 && fabs(d - prev_d) > curve_max[off]) curve_max[off] = fabs(d - prev_d);
            prev_d = d;
          }
          prev = e;
        }
      }
      int md = max_pixel_diff(px[0], px[1], (size_t)PW * PH * 4u);
      // (on the stripes, every row the same but for the blur: no step or kink sharper than whole size's)
      if (v == 1) CHECK(step_max[0] <= step_max[1] && curve_max[0] <= curve_max[1]);
      printf("gles_render: prog_half %s post passes %d -> %d, blits %d -> %d, post pixels %.0fk -> %.0fk, blur in its "
             "slot %dx%d -> %dx%d, row step max %.2f -> %.2f, its change max %.2f -> %.2f, max_diff %d\n",
             names[v], draws[1], draws[0], blits[1], blits[0], post_px[1] / 1000.0, post_px[0] / 1000.0, slot_w[1],
             slot_h[1], slot_w[0], slot_h[0], step_max[1], step_max[0], curve_max[1], curve_max[0], md);
      free(px[0]);
      free(px[1]);
    }
    // k 0: a blur too small to halve (0.1 pt, 0.3 px at 3x) kept whole size, the same to the byte both ways
    {
      int n = 0;
      for (int i = 0; i < 40; i++)
        rect_at(a + n++ * MB_INST, 0, i * 5.0, W, 2.0, 0, 0.1 * (i % 9), 0.4, 0.9 - 0.02 * i, 0, W, H);
      float *g = a + n++ * MB_INST;
      prog_top_at(g, 0, W, TOP, -1, W, H);
      g[7] = 0.1f;
      unsigned char *px[2];
      int seen = 0;
      for (int off = 1; off >= 0; off--) {
        glass_forget();
        canvas_lost();
        prog_half_off = off;
        gl_present(a, n, 0.98, 0.98, 0.99);
        px[off] = pixels_of_fb(target_fb);
        for (int i = 0; i < MB_GLASS_SLOTS; i++)
          if (slots[i].valid && slots[i].grab.progressive) {
            seen++;
            CHECK(slots[i].grab.k == 0 && !slots[i].grab.half);
          }
      }
      prog_half_off = 0;
      CHECK(seen == 2);
      CHECK(memcmp(px[0], px[1], (size_t)PW * PH * 4u) == 0);
      free(px[0]);
      free(px[1]);
    }
    // over a surface that is not opaque (over_other: what the window shows under it composited after):
    // top-level clear progressive kind 5 enables through=1 and disables half-res (m->half == 0), so:
    //  (a) over an empty transparent surface, the band writes nothing (alpha == 0);
    //  (b) over an opaque white backing, the band + its rounded top corners stay alpha == 255 (no dark seam);
    //  (c) inside an internal offscreen layer (in_layer_render=1), through stays 0.
    {
      int n = 0;
      for (int i = 0; i < 40; i++)
        rect_at(a + n++ * MB_INST, 0, i * 5.0, W, 2.0, 0, 0.1 * (i % 9), 0.4, 0.9 - 0.02 * i, 0, W, H);
      float *g = a + n++ * MB_INST;
      prog_top_at(g, 0, W, TOP, -1, W, H);
      g[7] = 8.5f;
      g[11] = 0.0f;
      for (int i = 0; i < n - 1; i++) a[i * MB_INST + 11] = 0.0f;
      int prev_over = over_other;
      over_other = 1;
      prog_half_off = 0;
      glass_forget();
      canvas_lost();
      gl_present(a, n, 0.0, 0.0, 0.0);
      int found_slot = 0, got_through = 0, got_half = -1;
      for (int i = 0; i < MB_GLASS_SLOTS; i++) {
        if (slots[i].valid && slots[i].grab.progressive) {
          found_slot = 1;
          got_through = slots[i].grab.through;
          got_half = slots[i].grab.half;
        }
      }
      unsigned char *px = pixels_of_fb(target_fb);
      int cut = PH - (int)(TOP * 3.0);
      int max_empty_a = 0;
      for (int y = cut; y < PH; y++) {
        for (int x = 0; x < PW; x++) {
          int al = px[((size_t)y * PW + x) * 4 + 3];
          if (al > max_empty_a) max_empty_a = al;
        }
      }
      free(px);
      // (b) Opaque white backing covering the band with rounded corners (r=16) to test antialiased cover division in Pass 1
      //     and verify RGB stays white (catches dark opaque seams that alpha==255 alone would miss):
      int nb = 0;
      rect_at(a + nb++ * MB_INST, 0, 0, W, H, 0, 1.0, 1.0, 1.0, 0, W, H);
      float *gb = a + nb++ * MB_INST;
      prog_top_at(gb, 0, W, TOP, -2, W, H);
      gb[7] = 8.5f;
      gb[11] = 0.0f;
      gb[36] = 16.0f; gb[37] = 16.0f; gb[38] = 16.0f; gb[39] = 16.0f;
      glass_forget();
      canvas_lost();
      gl_present(a, nb, 0.0, 0.0, 0.0);
      px = pixels_of_fb(target_fb);
      int min_opaque_a = 255, min_opaque_rgb = 255;
      for (int y = cut; y < PH; y++) {
        for (int x = 0; x < PW; x++) {
          const unsigned char *q = px + ((size_t)y * PW + x) * 4;
          if (q[3] < min_opaque_a) min_opaque_a = q[3];
          for (int c = 0; c < 3; c++)
            if (q[c] < min_opaque_rgb) min_opaque_rgb = q[c];
        }
      }
      free(px);
      // (b2) Uniform 0.5-alpha white backing + rounded clip (rclip=20pt, so `cover` is fractional on the curved edge):
      //      Pass 1 eraseK must divide by `cover` so the antialiased clip edge keeps alpha==128 (+-2), no bulge.
      int nc = 0;
      rect_at(a + nc++ * MB_INST, 0, 0, W, H, 0, 1.0, 1.0, 1.0, 0, W, H);
      a[11] = 0.5f;
      float *gc = a + nc++ * MB_INST;
      prog_top_at(gc, 0, W, TOP, -3, W, H);
      gc[7] = 8.5f;
      gc[11] = 0.0f;
      gc[24] = 20.0f; gc[25] = 20.0f; gc[26] = 20.0f; gc[27] = 20.0f;
      round_clip_of(gc);
      glass_forget();
      canvas_lost();
      gl_present(a, nc, 0.0, 0.0, 0.0);
      px = pixels_of_fb(target_fb);
      int max_half_a = 0, min_half_a = 255;
      for (int y = cut; y < PH; y++) {
        for (int x = 0; x < PW; x++) {
          int al = px[((size_t)y * PW + x) * 4 + 3];
          if (al > max_half_a) max_half_a = al;
          if (al < min_half_a) min_half_a = al;
        }
      }
      free(px);
      // (c) Internal layer isolation (in_layer_render=1): through must stay 0.
      int prev_layer = in_layer_render;
      in_layer_render = 1;
      glass_forget();
      canvas_lost();
      gl_present(a, nb, 0.0, 0.0, 0.0);
      int layer_through = -1;
      for (int i = 0; i < MB_GLASS_SLOTS; i++) {
        if (slots[i].valid && slots[i].grab.progressive) layer_through = slots[i].grab.through;
      }
      in_layer_render = prev_layer;
      // (d) Opaque vs transparent equivalence (tint + rim + saturation all on) and active-rim check:
      //     rim at the band foot follows the same edge_a fade as the opaque path (unchanged by this commit).
      int nd = 0;
      rect_at(a + nd++ * MB_INST, 0, 0, W, H, 0, 0.12, 0.22, 0.42, 0, W, H);
      float *gd = a + nd++ * MB_INST;
      prog_top_at(gd, 0, W, TOP, -4, W, H);
      gd[55] = 20.0f; // keep fade ramp fixed even when dump mode raises TOP from 40 to 100
      gd[6] = 1.3f;
      gd[7] = 16.0f;
      gd[8] = 0.95f; gd[9] = 0.97f; gd[10] = 1.0f; gd[11] = 0.55f;
      gd[12] = 0.25f; gd[13] = 0.45f; gd[14] = 0.25f; gd[15] = 1.0f;
      // 1) Opaque surface (old path): through must be 0
      over_other = 0;
      glass_forget();
      canvas_lost();
      gl_present(a, nd, 0.12, 0.22, 0.42);
      int opaque_through = -1;
      for (int i = 0; i < MB_GLASS_SLOTS; i++) {
        if (slots[i].valid && slots[i].grab.progressive) opaque_through = slots[i].grab.through;
      }
      unsigned char *op_px = pixels_of_fb(target_fb);
      // 2) Transparent surface (through path)
      over_other = 1;
      glass_forget();
      canvas_lost();
      gl_present(a, nd, 0.0, 0.0, 0.0);
      unsigned char *tr_px = pixels_of_fb(target_fb);
      int mid_x = PW / 2;
      int equiv_max_diff = 0;
      for (int y = cut - 1; y < PH; y++) {
        const unsigned char *p0 = op_px + ((size_t)y * PW + mid_x) * 4;
        const unsigned char *p1 = tr_px + ((size_t)y * PW + mid_x) * 4;
        for (int c = 0; c < 4; c++) {
          int d = abs((int)p1[c] - (int)p0[c]);
          if (d > equiv_max_diff) equiv_max_diff = d;
        }
      }
      // 3) Transparent surface with rim zeroed: cut+1 must differ >= 20/255 from the rim-lit render
      gd[12] = 0.0f; gd[13] = 0.0f; gd[14] = 0.0f;
      glass_forget();
      canvas_lost();
      gl_present(a, nd, 0.0, 0.0, 0.0);
      unsigned char *norim_px = pixels_of_fb(target_fb);
      int rim_cut1_diff = 0;
      {
        const unsigned char *p_rim = tr_px + ((size_t)(cut + 1) * PW + mid_x) * 4;
        const unsigned char *p_no = norim_px + ((size_t)(cut + 1) * PW + mid_x) * 4;
        for (int c = 0; c < 3; c++) {
          int d = abs((int)p_rim[c] - (int)p_no[c]);
          if (d > rim_cut1_diff) rim_cut1_diff = d;
        }
      }
      free(op_px);
      free(tr_px);
      free(norim_px);
      // (e) In-frame blur/composition layers (kind 14 -> 50%-opaque sharp-edged block -> progressive kind 5 -> kind 15)
      //     on transparent surface: both sigma == 0 (slot 6 = 1) and sigma > 0 follow top-level replace rule:
      //     - Untinted pass: green half matches outside green byte-for-byte, empty probe stays (0,0,0,0), 50% block
      //       interior has alpha in [124,132] (skipping erase yields ~191), and sharp edge +-1pt shows outward blur.
      //     - Tinted pass vs no-glass baseline (separates "glass drew" from "glass skipped" even when sigma > 0 blurs
      //       the block edge by itself): block premul RGBA is (0.1, 0.3, 0.45, 0.5) => baseline R - G = -0.2 (-51/255).
      //       Pure red tint (1, 0, 0, ta=0.5) at fade_r=1 (soft_w=1, sat=1) gives g3 = b4.rgb*(1-ta) + col*ta =
      //       (0.55, 0.15, 0.225) => R - G = +0.40 (~102/255, delta ~153/255 over baseline), and empty gap ga = 0.5 (~128).
      float layer_sigmas[2] = {0.0f, 4.0f};
      for (int si = 0; si < 2; si++) {
        int ne = 0;
        rect_at(a + ne++ * MB_INST, 0, 0, 60.0, H, 0, 0.1, 0.8, 0.2, 0, W, H);
        float *l14 = a + ne++ * MB_INST;
        rect_at(l14, 0, 0, W, TOP, 14, 0, 0, 0, 0, W, H);
        l14[6] = 1.0f; l14[7] = layer_sigmas[si]; l14[11] = 1.0f;
        float *hb = a + ne++ * MB_INST;
        rect_at(hb, 104.0, 0.0, 44.0, 28.0, 0, 0.2, 0.6, 0.9, 0, W, H);
        hb[11] = 0.5f;
        float *ge = a + ne++ * MB_INST;
        prog_top_at(ge, 0, W, TOP, -10 - si, W, H);
        ge[6] = 1.0f; ge[7] = 6.0f; ge[11] = 0.0f;
        float *l15 = a + ne++ * MB_INST;
        rect_at(l15, 0, 0, W, TOP, 15, 0, 0, 0, 0, W, H);
        l15[7] = layer_sigmas[si]; l15[11] = 1.0f;
        glass_forget();
        canvas_lost();
        gl_present(a, ne, 0.0, 0.0, 0.0);
        px = pixels_of_fb(target_fb);
        int gy = PH - 10 * 3;
        const unsigned char *out_g = px + ((size_t)24 * PW + 25 * 3) * 4;
        const unsigned char *in_g = px + ((size_t)gy * PW + 25 * 3) * 4;
        const unsigned char *in_e = px + ((size_t)gy * PW + 78 * 3) * 4;
        size_t half_off = ((size_t)gy * PW + 126 * 3) * 4;
        size_t empty_off = ((size_t)gy * PW + 78 * 3) * 4;
        int half_a = px[half_off + 3];
        int edge_out_a = px[((size_t)gy * PW + 103 * 3) * 4 + 3];
        int edge_in_a = px[((size_t)gy * PW + 105 * 3) * 4 + 3];

        // Tinted pass: same layer & sigma with pure red tint (1, 0, 0, alpha 0.5)
        ge[8] = 1.0f; ge[9] = 0.0f; ge[10] = 0.0f; ge[11] = 0.5f;
        ge[20] = (float)(-14 - si);
        glass_forget();
        canvas_lost();
        gl_present(a, ne, 0.0, 0.0, 0.0);
        unsigned char *tpx = pixels_of_fb(target_fb);
        int tint_rg = (int)tpx[half_off + 0] - (int)tpx[half_off + 1];
        int tint_empty_a = tpx[empty_off + 3];

        // No-glass baseline: same layer & sigma with progressive kind 5 removed
        int nb0 = 0;
        rect_at(a + nb0++ * MB_INST, 0, 0, 60.0, H, 0, 0.1, 0.8, 0.2, 0, W, H);
        l14 = a + nb0++ * MB_INST;
        rect_at(l14, 0, 0, W, TOP, 14, 0, 0, 0, 0, W, H);
        l14[6] = 1.0f; l14[7] = layer_sigmas[si]; l14[11] = 1.0f;
        hb = a + nb0++ * MB_INST;
        rect_at(hb, 104.0, 0.0, 44.0, 28.0, 0, 0.2, 0.6, 0.9, 0, W, H);
        hb[11] = 0.5f;
        l15 = a + nb0++ * MB_INST;
        rect_at(l15, 0, 0, W, TOP, 15, 0, 0, 0, 0, W, H);
        l15[7] = layer_sigmas[si]; l15[11] = 1.0f;
        glass_forget();
        canvas_lost();
        gl_present(a, nb0, 0.0, 0.0, 0.0);
        unsigned char *bpx = pixels_of_fb(target_fb);
        int base_rg = (int)bpx[half_off + 0] - (int)bpx[half_off + 1];
        int tint_delta = tint_rg - base_rg;
        const unsigned char *base_e = bpx + empty_off;

        printf("gles_render: prog_half inframe_layer sigma=%.0f out_g=(%u,%u,%u,%u) in_g=(%u,%u,%u,%u) in_e=(%u,%u,%u,%u) half_a=%d edge_out=%d edge_in=%d tint_rg=%d base_rg=%d delta=%d tint_empty_a=%d base_e=(%u,%u,%u,%u)\n",
               layer_sigmas[si], out_g[0], out_g[1], out_g[2], out_g[3],
               in_g[0], in_g[1], in_g[2], in_g[3], in_e[0], in_e[1], in_e[2], in_e[3],
               half_a, edge_out_a, edge_in_a,
               tint_rg, base_rg, tint_delta, tint_empty_a,
               base_e[0], base_e[1], base_e[2], base_e[3]);
        CHECK(memcmp(in_g, out_g, 4) == 0);
        CHECK(in_e[0] == 0 && in_e[1] == 0 && in_e[2] == 0 && in_e[3] == 0);
        CHECK(half_a >= 124 && half_a <= 132);
        CHECK(edge_out_a >= 8 && edge_in_a <= 120);
        CHECK(base_rg <= 4);
        CHECK(tint_delta >= 75);
        CHECK(tint_empty_a > 0);
        CHECK(base_e[0] == 0 && base_e[1] == 0 && base_e[2] == 0 && base_e[3] == 0);
        free(px);
        free(tpx);
        free(bpx);
      }
      // (g) Saturation alpha legalization, synchronized dither (flat + white tail), and non-progressive kind 5
      //     opaque guard on transparent surface:
      int a_plain = 0, a_sat13 = 0;
      for (int si = 0; si < 2; si++) {
        int ng = 0;
        float *rb = a + ng++ * MB_INST;
        rect_at(rb, 0, 0, 48.0, TOP, 0, 1.0, 0.0, 0.0, 0, W, H);
        rb[11] = 0.85f;
        float *gg = a + ng++ * MB_INST;
        prog_top_at(gg, 0, W, TOP, -30 - si, W, H);
        gg[6] = si ? 1.3f : 1.0f;
        gg[7] = 8.5f; gg[11] = 0.0f;
        glass_forget(); canvas_lost();
        gl_present(a, ng, 0.0, 0.0, 0.0);
        px = pixels_of_fb(target_fb);
        int al = px[((size_t)(PH - 10 * 3) * PW + 50 * 3) * 4 + 3];
        if (si == 0) a_plain = al; else a_sat13 = al;
        free(px);
      }
      // Flat-region sync dither (white ta = 128.5/255 over empty transparent surface: r==g==b==a and 128/129 split)
      // + white-tail r==g==b==a
      int dither_128 = 0, dither_129 = 0, dither_other = 0, dither_total = 0;
      {
        int ng = 0;
        float *gg = a + ng++ * MB_INST;
        prog_top_at(gg, 0, W, TOP, -32, W, H);
        gg[6] = 1.0f; gg[7] = 8.5f;
        gg[8] = 1.0f; gg[9] = 1.0f; gg[10] = 1.0f; gg[11] = 128.5f / 255.0f;
        glass_forget(); canvas_lost();
        gl_present(a, ng, 0.0, 0.0, 0.0);
        px = pixels_of_fb(target_fb);
        for (int y = PH - 16 * 3; y < PH - 4 * 3; y++) {
          for (int x = 16; x < PW - 16; x++) {
            const unsigned char *q = px + ((size_t)y * PW + x) * 4;
            int al = q[3];
            if (q[0] != al || q[1] != al || q[2] != al) dither_other++;
            else if (al == 128) dither_128++;
            else if (al == 129) dither_129++;
            else dither_other++;
            dither_total++;
          }
        }
        free(px);
      }
      int tail_px = 0, tail_bad = 0;
      {
        int ng = 0;
        rect_at(a + ng++ * MB_INST, 0, 0, 48.0, TOP, 0, 1.0, 1.0, 1.0, 0, W, H);
        float *gg = a + ng++ * MB_INST;
        prog_top_at(gg, 0, W, TOP, -33, W, H);
        gg[6] = 1.0f; gg[7] = 8.5f; gg[11] = 0.0f;
        glass_forget(); canvas_lost();
        gl_present(a, ng, 0.0, 0.0, 0.0);
        px = pixels_of_fb(target_fb);
        for (int y = PH - 16 * 3; y < PH - 4 * 3; y++) {
          for (int x = 50 * 3; x < 64 * 3; x++) {
            const unsigned char *q = px + ((size_t)y * PW + x) * 4;
            if (q[3] > 0 && q[3] < 255) {
              tail_px++;
              if (q[0] != q[3] || q[1] != q[3] || q[2] != q[3]) tail_bad++;
            }
          }
        }
        free(px);
      }
      int nonprog_a = 0, nonprog_through = -1;
      {
        int ng = 0;
        float *gg = a + ng++ * MB_INST;
        prog_top_at(gg, 0, W, TOP, -34, W, H);
        gg[7] = 8.5f; gg[11] = 0.0f; gg[22] = 0.0f;
        glass_forget(); canvas_lost();
        gl_present(a, ng, 0.0, 0.0, 0.0);
        for (int i = 0; i < MB_GLASS_SLOTS; i++) {
          if (slots[i].valid && slots[i].tid == -34) nonprog_through = slots[i].grab.through;
        }
        px = pixels_of_fb(target_fb);
        nonprog_a = px[((size_t)(PH - 10 * 3) * PW + PW / 2) * 4 + 3];
        free(px);
      }
      // (f) Real partial redraw on transparent surface (over_other=1): place progressive glass in top-left
      //     (x=0..60, y=0..30, blur=6) and a sentinel rect at (110..142, 76..92) well outside both dirty and
      //     glass capture. After cold draw, mutate both bar 2 (inside dirty) and the sentinel's color (outside
      //     dirty), report only (0, 0, 64, 34) dirty, and present:
      //     1) sentinel pixel must keep its old color (proves partial redraw, not a full-frame fallback);
      //     2) restoring sentinel to old color and cold-drawing must match pixel-for-pixel.
      int prev_off = offscreen, prev_pw = gl_parts_whole, prev_vhp = vhp, prev_vy0 = vy0;
      offscreen = 1; gl_parts_whole = 0; vhp = PH; vy0 = 0;
      int nf = 0;
      rect_at(a + nf++ * MB_INST, 8, 8, 44, 5, 0, 0.1, 0.3, 0.9, 0, W, H);
      rect_at(a + nf++ * MB_INST, 8, 18, 44, 5, 0, 0.9, 0.2, 0.2, 0, W, H);
      rect_at(a + nf++ * MB_INST, 110, 76, 32, 16, 0, 0.2, 0.8, 0.2, 0, W, H);
      float *gf = a + nf++ * MB_INST;
      prog_top_at(gf, 0, 60, 30, -20, W, H);
      gf[7] = 6.0f; gf[11] = 0.0f;
      glass_forget();
      canvas_lost();
      dirty_told = dirty_whole = dirty_n = 0;
      gl_present(a, nf, 0.0, 0.0, 0.0);
      unsigned char *init_px = pixels_of_fb(target_fb);
      int sent_off = ((PH - 84 * 3) * PW + 126 * 3) * 4;
      unsigned char sent_old[4];
      memcpy(sent_old, init_px + sent_off, 4);
      free(init_px);
      // Mutate bar 2 inside dirty and sentinel color outside dirty; mark only top-left dirty
      a[1 * MB_INST + 1] = 22.0f;
      a[2 * MB_INST + 8] = 0.9f; a[2 * MB_INST + 9] = 0.1f; a[2 * MB_INST + 10] = 0.8f;
      gl_dirty_add(0.0, 0.0, 64.0, 34.0);
      gl_present(a, nf, 0.0, 0.0, 0.0);
      unsigned char *part_px = pixels_of_fb(target_fb);
      unsigned char sent_after[4];
      memcpy(sent_after, part_px + sent_off, 4);
      int sent_kept = (memcmp(sent_after, sent_old, 4) == 0);
      // Restore sentinel to old color and cold-draw full frame; must match partial frame pixel-for-pixel
      a[2 * MB_INST + 8] = 0.2f; a[2 * MB_INST + 9] = 0.8f; a[2 * MB_INST + 10] = 0.2f;
      glass_forget();
      canvas_lost();
      dirty_told = dirty_whole = dirty_n = 0;
      gl_present(a, nf, 0.0, 0.0, 0.0);
      unsigned char *cold_px = pixels_of_fb(target_fb);
      int part_diff = 0;
      for (int i = 0; i < PW * PH; i++) {
        if (memcmp(part_px + (size_t)i * 4, cold_px + (size_t)i * 4, 4) != 0) part_diff++;
      }
      free(part_px);
      free(cold_px);
      offscreen = prev_off; gl_parts_whole = prev_pw; vhp = prev_vhp; vy0 = prev_vy0;
      over_other = prev_over;
      printf("gles_render: prog_half over_other through=%d half=%d max_empty_a=%d min_opaque_a=%d min_opaque_rgb=%d half_a=[%d,%d] layer_through=%d opaque_through=%d equiv_max_diff=%d rim_cut1_diff=%d sat_lift=%d->%d dither=(%d,%d,%d/%d) tail=(%d/%d) nonprog=(a=%d,thr=%d) partial(sent_old=(%u,%u,%u,%u),sent_after=(%u,%u,%u,%u),kept=%d,diff=%d)\n",
             got_through, got_half, max_empty_a, min_opaque_a, min_opaque_rgb, min_half_a, max_half_a, layer_through,
             opaque_through, equiv_max_diff, rim_cut1_diff, a_plain, a_sat13,
             dither_128, dither_129, dither_other, dither_total, tail_bad, tail_px, nonprog_a, nonprog_through,
             sent_old[0], sent_old[1], sent_old[2], sent_old[3],
             sent_after[0], sent_after[1], sent_after[2], sent_after[3],
             sent_kept, part_diff);
      CHECK(found_slot == 1 && got_through == 1 && got_half == 0);
      CHECK(max_empty_a == 0);
      CHECK(min_opaque_a == 255 && min_opaque_rgb >= 254);
      CHECK(min_half_a >= 126 && max_half_a <= 130);
      CHECK(layer_through == 0);
      CHECK(opaque_through == 0);
      CHECK(equiv_max_diff <= 3 && rim_cut1_diff >= 20);
      CHECK(a_sat13 > a_plain);
      CHECK(dither_other == 0 && dither_128 * 100 >= dither_total * 35 && dither_129 * 100 >= dither_total * 35);
      CHECK(tail_px > 0 && tail_bad == 0);
      CHECK(nonprog_through == 0 && nonprog_a == 255);
      CHECK(sent_kept == 1 && part_diff == 0);
    }
    // over a native view's hole in an opaque surface (a page under a bar's scroll edge): the band's veil alone stays in
    // the canvas there, its alpha falling evenly to none at the band's foot, so the view shows under it; opaque, the
    // hole's nothing was frosted into a black band. Beside the hole the canvas stays opaque and white, and a view the
    // canvas draws itself (none under it) lets nothing through.
    {
      const int prev_over = over_other;
      over_other = 0;
      int top_a = -1, no_view_a = -1, foot_a = -1, below_a = -1, rise = 0, bad_premul = 0, beside_a = 255, beside_rgb = 255;
      for (int pass = 0; pass < 2; pass++) {
        test_under_tid = pass == 0 ? MB_VIEW_TEX + 1 : 0;
        int nh = 0;
        rect_at(a + nh++ * MB_INST, 0, 0, W, H, 0, 1.0, 1.0, 1.0, 0, W, H);
        rect_at(a + nh++ * MB_INST, W / 2.0, 0, W / 2.0, H, 9, 1.0, 1.0, 1.0, MB_VIEW_TEX + 1, W, H);
        float *gh = a + nh++ * MB_INST;
        prog_top_at(gh, 0, W, TOP, -9, W, H);
        gh[8] = gh[9] = gh[10] = 1.0f;
        gh[11] = 0.5f;
        gh[55] = (float)TOP;
        glass_forget();
        canvas_lost();
        gl_present(a, nh, 1.0, 1.0, 1.0);
        unsigned char *hp = pixels_of_fb(target_fb);
        const int foot = PH - (int)(TOP * 3.0), hx = PW * 7 / 8;
        if (pass) {
          no_view_a = hp[((size_t)(PH - 1) * PW + hx) * 4 + 3];
          free(hp);
          break;
        }
        top_a = hp[((size_t)(PH - 1) * PW + hx) * 4 + 3];
        foot_a = hp[((size_t)(foot + 1) * PW + hx) * 4 + 3];
        below_a = hp[((size_t)(foot - 6) * PW + hx) * 4 + 3];
        for (int y = foot; y < PH; y++) {
          const unsigned char *q = hp + ((size_t)y * PW + hx) * 4;
          if (q[0] > q[3] || q[1] > q[3] || q[2] > q[3]) bad_premul++;
          if (y > foot && (int)q[3] < (int)q[3 - 4 * PW] - 1) rise++;
          const unsigned char *b = hp + ((size_t)y * PW + PW / 16) * 4;
          if (b[3] < beside_a) beside_a = b[3];
          for (int c = 0; c < 3; c++)
            if (b[c] < beside_rgb) beside_rgb = b[c];
        }
        free(hp);
      }
      test_under_tid = 0;
      over_other = prev_over;
      glass_forget();
      canvas_lost();
      printf("gles_render: prog over a view's hole alpha top=%d foot=%d below=%d rises=%d bad_premul=%d beside a=%d "
             "rgb=%d, no view under a=%d\n", top_a, foot_a, below_a, rise, bad_premul, beside_a, beside_rgb,
             no_view_a);
      CHECK(no_view_a == 255);
      CHECK(top_a >= 120 && top_a <= 136);
      CHECK(foot_a <= 4 && below_a == 0);
      CHECK(rise == 0 && bad_premul == 0);
      CHECK(beside_a == 255 && beside_rgb >= 254);
    }
    // the soft edge's halo half size as whole: a blue band just under the top bar's foot (blur 32: a 32 pt halo, the
    // capture reaching 64 pt past the foot) comes up into the bar's fading half no less than whole size's (the halo
    // mixed in by w_halo over the frosted program's lift, so that lifted it is w_halo of what shows)
    {
      int n = 0;
      rect_at(a + n++ * MB_INST, 0, 0, W, H, 0, 1.0, 1.0, 1.0, 0, W, H);
      rect_at(a + n++ * MB_INST, 0, TOP, W, 30.0, 0, 0.1, 0.3, 1.0, 0, W, H);
      float *g = a + n++ * MB_INST;
      prog_top_at(g, 0, W, TOP, -1, W, H);
      g[7] = 32.0f;
      g[11] = 0.0f;
      int blue[2], halves = 0;
      for (int off = 1; off >= 0; off--) {
        glass_forget();
        canvas_lost();
        prog_half_off = off;
        gl_present(a, n, 1.0, 1.0, 1.0);
        for (int i = 0; i < MB_GLASS_SLOTS; i++)
          if (slots[i].valid && slots[i].grab.progressive && slots[i].grab.half) halves++;
        unsigned char *px = pixels_of_fb(target_fb);
        // (GL's rows from the foot: 3/4 down the bar, where its fade is half way)
        const unsigned char *p = px + ((size_t)(PH - (int)(TOP * 0.75 * 3.0)) * PW + PW / 2) * 4;
        blue[off] = (int)p[2] - (int)p[0];
        free(px);
      }
      prog_half_off = 0;
      printf("gles_render: prog_half halo blue - red 3/4 down the bar %d -> %d\n", blue[1], blue[0]);
      CHECK(halves == 1);
      CHECK(blue[1] >= 8 && blue[0] * 10 >= blue[1] * 9 && blue[0] <= blue[1] + 6);
    }
    // The post program not made (blur_into's fallback): a half size blur's slot the capture halved, the same to the
    // byte from target_fb as from a chain's copy of it (lv[0]), on a capture odd both ways (17 x 19) of one pixel wide
    // stripes
    {
      CHECK(ensure_levels(17, 19));
      level lo = level_tex(GL_RGB10_A2, 9, 10);
      CHECK(lo.fb != 0);
      Grab m;
      memset(&m, 0, sizeof m);
      m.w = 17; m.h = 19; m.top = PH; m.k = 1; m.progressive = 1; m.half = 1; m.vis_w = 17; m.vis_h = 19;
      static unsigned char stripes[19][17][4];
      for (int y = 0; y < 19; y++)
        for (int x = 0; x < 17; x++) {
          unsigned char *q = stripes[y][x];
          q[0] = q[1] = q[2] = (unsigned char)((x % 2) * 255);
          q[3] = 255;
        }
      glBindTexture(GL_TEXTURE_2D, ph_tex);
      glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
      glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 17, 19, GL_RGBA, GL_UNSIGNED_BYTE, stripes);
      static unsigned char got[2][10][9][4];
      gl_chain_draw chain;
      memset(&chain, 0, sizeof chain);
      chain.n = 1;
      blur_post_fail = 1;
      for (int i = 0; i < 2; i++) {
        blur_chain = i ? &chain : NULL;
        CHECK(blur_into(&m, &lo));
        gl_bind_fb(GL_READ_FRAMEBUFFER, lo.fb);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, 9, 10, GL_RGBA, GL_UNSIGNED_BYTE, got[i]);
      }
      blur_chain = NULL;
      blur_post_fail = 0;
      gl_glass_failed = 0;
      printf("gles_render: prog_half post fallback 17x19 stripes from the surface / the chain's copy: %d/%d %d/%d\n",
             got[0][0][0][0], got[1][0][0][0], got[0][0][8][0], got[1][0][8][0]);
      CHECK(memcmp(got[0], got[1], sizeof got[0]) == 0);
      // (each texel the mean of its 2 x 2, the odd last column its own pixel's)
      CHECK(abs((int)got[0][0][0][0] - 128) <= 1 && got[0][0][8][0] == 0);
      drop_levels(&lo, 1);
    }
    // A progressive glass with any of its rims lit (edge, lit, back: c2.xyz) kept whole size (Grab.half 0), drawn the
    // same to the byte whether prog_half_off or not: over a surface that is not opaque, the 8 rows from its cut up, at
    // its corner and its middle, each of the 7 rims' mixes
    for (int mask = 1; mask <= 7; mask++) {
      prog_top_at(a, 0, W, TOP, -1, W, H);
      a[7] = 8.5f;
      a[12] = mask & 1 ? 1.0f : 0.0f;
      a[13] = mask & 2 ? 1.0f : 0.0f;
      a[14] = mask & 4 ? 1.0f : 0.0f;
      unsigned char rows[2][8][2];
      for (int off = 1; off >= 0; off--) {
        int prev_over = over_other;
        over_other = 1;
        prog_half_off = off;
        glass_forget();
        canvas_lost();
        gl_present(a, 1, 0.0, 0.0, 0.0);
        over_other = prev_over;
        unsigned char *px = pixels_of_fb(target_fb);
        for (int j = 0; j < 8; j++) {
          rows[off][j][0] = px[((size_t)(PH - (int)(TOP * 3.0) + j) * PW) * 4 + 3];
          rows[off][j][1] = px[((size_t)(PH - (int)(TOP * 3.0) + j) * PW + PW / 2) * 4 + 3];
        }
        free(px);
        for (int i = 0; i < MB_GLASS_SLOTS; i++)
          if (slots[i].valid && slots[i].grab.progressive) CHECK(!slots[i].grab.half);
      }
      prog_half_off = 0;
      CHECK(memcmp(rows[0], rows[1], sizeof rows[0]) == 0);
      if (mask == 1)
        printf("gles_render: prog_half rim lit, alpha from the cut up (middle): %d %d %d %d\n", rows[0][0][1],
               rows[0][1][1], rows[0][2][1], rows[0][3][1]);
    }
    CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
    glass_forget();
    canvas_lost();
    glDeleteFramebuffers(1, &ph_fb);
    glDeleteTextures(1, &ph_tex);
    target_fb = saved_tfb;
    fb_w = saved_fw;
    fb_h = saved_fh;
    cur_w = saved_w;
    cur_h = saved_h;
    cur_scale = saved_sc;
    glBindFramebuffer(GL_FRAMEBUFFER, target_fb);
    if (failed == f0) printf("gles_render: prog_half ok\n");
  }

  // shift_ground: glass in what scrolls (a card of dense glass) over a page's ground that does not: the ground one colour
  // over all of the capture's, where it was and where it is, paints the same in both, so the card's capture is shown
  // from the slot made a few pixels up, the rest moved with it; the same as drawn cold. Not where the ground is anything
  // but that: rounded, a fraction short of opaque, cut short of the capture, fading, another colour (each a ground the
  // slot's and this one's captures do not hold the same).
  SEG(shift_ground) {
    int f0 = failed;
    double saved_w = cur_w, saved_h = cur_h, saved_sc = cur_scale;
    cur_scale = 2.0;
    cur_w = (double)fb_w / 2.0;
    cur_h = (double)fb_h / 2.0;
    const double W = cur_w, H = cur_h;
    enum { SG_NONE, SG_ROUND, SG_ALPHA, SG_CLIP, SG_FADE, SG_COLOUR, SG_N };
    const char *names[SG_N] = {"plain", "rounded", "alpha", "clipped", "fading", "colour"};
    float a[40 * MB_INST];
    for (int v = 0; v < SG_N; v++) {
      int hits = 0, blurs = 0, same = 1;
      glass_forget(); canvas_lost();
      for (int fi = 0; fi < 2; fi++) {
        double dy = fi * -3.0;
        int n = 0;
        float *gr = a + n++ * MB_INST;
        rect_at(gr, 0, 0, W, H, 0, 0.97, 0.96, 0.94, 0, W, H);
        if (fi == 1) {
          if (v == SG_ROUND) gr[4] = 2.0f;
          if (v == SG_ALPHA) gr[11] = 0.99f;
          if (v == SG_CLIP) gr[19] = 150.0f;
          if (v == SG_FADE) { gr[52] = 100.0f; gr[53] = 40.0f; }
          if (v == SG_COLOUR) gr[8] = 0.96f;
        }
        for (int i = 0; i < 30; i++)
          rect_at(a + n++ * MB_INST, 6 + (i % 4) * 7.0, 60 + i * 6.0 + dy, 80 + (i % 3) * 20.0, 3, 0, 0.2 + 0.02 * i,
                  0.3, 0.6 - 0.01 * i, 0, W, H);
        float *g = a + n++ * MB_INST;
        rect_at(g, 12, 100 + dy, W - 24, 60, 6, 0.992, 0.988, 0.992, -1, W, H);
        g[4] = 26.0f; g[6] = 1.0f; g[7] = 14.0f; g[11] = 0.8f; g[21] = 20.0f;
        int h0 = glass_shift_hits, b;
        if (fi == 0) {
          gl_present(a, n, 1.0, 1.0, 1.0);
        } else {
          same = same_as_cold(a, n, &b);
          hits = glass_shift_hits - h0;
          blurs = b;
        }
      }
      if (v == SG_NONE) CHECK(hits == 1 && blurs == 0 && same);
      else CHECK(hits == 0 && blurs == 1 && same);
      if (failed != f0) fprintf(stderr, "gles_render_test: shift_ground %s hits=%d blurs=%d same=%d\n", names[v], hits, blurs, same);
    }
    CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
    cur_w = saved_w; cur_h = saved_h; cur_scale = saved_sc;
    glass_forget(); canvas_lost();
    if (failed == f0) printf("gles_render: shift_ground ok\n");
  }

  // shift_ground_reach: the same ground, still over all the slot's capture where it was, but not over what glass under
  // the card read past it then (that glass's own capture reaching off the ground, into the frame's clear): not shown
  // from the slot, the frame as drawn cold.
  SEG(shift_ground_reach) {
    int f0 = failed;
    double saved_w = cur_w, saved_h = cur_h, saved_sc = cur_scale;
    cur_scale = 2.0;
    cur_w = (double)fb_w / 2.0;
    cur_h = (double)fb_h / 2.0;
    const double W = cur_w, H = cur_h;
    float a[40 * MB_INST];
    int hits = 0, blurs = 0, same = 1;
    glass_forget(); canvas_lost();
    for (int fi = 0; fi < 2; fi++) {
      double dy = fi * 20.0;
      int n = 0;
      rect_at(a + n++ * MB_INST, 0, 50, W, H - 50, 0, 0.30, 0.40, 0.90, 0, W, H);
      for (int i = 0; i < 20; i++)
        rect_at(a + n++ * MB_INST, 6 + (i % 4) * 7.0, 110 + i * 6.0 + dy, 80, 3, 0, 0.9, 0.8 - 0.02 * i, 0.2, 0, W, H);
      // (dense glass first, its capture reaching 64 pt up: into the clear above the ground while it is at 100; the card's
      // capture, 20 pt lower, on the ground)
      float *e = a + n++ * MB_INST;
      rect_at(e, 30, 100 + dy, 60, 30, 6, 0.992, 0.988, 0.992, -2, W, H);
      e[4] = 15.0f; e[6] = 1.0f; e[7] = 14.0f; e[11] = 0.8f; e[21] = 20.0f;
      float *g = a + n++ * MB_INST;
      rect_at(g, 12, 120 + dy, W - 24, 60, 6, 0.992, 0.988, 0.992, -1, W, H);
      g[4] = 26.0f; g[6] = 1.0f; g[7] = 14.0f; g[11] = 0.8f; g[21] = 20.0f;
      int h0 = glass_shift_hits, b;
      if (fi == 0) {
        gl_present(a, n, 1.0, 0.0, 0.0);
      } else {
        b = blurs_made;
        gl_present(a, n, 1.0, 0.0, 0.0);
        hits = glass_shift_hits - h0;
        blurs = blurs_made - b;
        unsigned char *warm = pixels_of_fb(target_fb);
        glass_forget(); canvas_lost();
        gl_present(a, n, 1.0, 0.0, 0.0);
        unsigned char *cold = pixels_of_fb(target_fb);
        same = max_pixel_diff(warm, cold, (size_t)fb_w * (size_t)fb_h * 4u) == 0;
        free(warm);
        free(cold);
      }
    }
    CHECK(hits == 0 && blurs == 2 && same);
    if (failed != f0) fprintf(stderr, "gles_render_test: shift_ground_reach hits=%d blurs=%d same=%d\n", hits, blurs, same);
    CHECK(feedback_loops == 0 && glGetError() == GL_NO_ERROR);
    cur_w = saved_w; cur_h = saved_h; cur_scale = saved_sc;
    glass_forget(); canvas_lost();
    if (failed == f0) printf("gles_render: shift_ground_reach ok\n");
  }

  // floor_reads: a floor after glass kept where nothing after it can read what that glass left (under_floor_ok,
  // floor_reads_before): adaptive ink after glass drawn since the floor, away from the early glass's adaptive state,
  // and adaptive glass away from it; not ink with no glass since the floor (the backdrop bound the early glass's), nor
  // after glass since that binds nothing (cut to nothing, out of the window, in a blur layer), ink or adaptive glass
  // where the early glass's adaptive state is (a merged group's anywhere in its bounds, its gap between capsules too;
  // a merged group after the floor by its bounds' middle), bare words (their eased state), nor more early adaptive
  // glass than can be listed.
  SEG(floor_reads) {
    int f0 = failed;
    double saved_w = cur_w, saved_h = cur_h;
    const double W = 300.0, H = 600.0;
    cur_w = W;
    cur_h = H;
    float a[48 * MB_INST];
    enum { FR_APART, FR_NO_EARLY, FR_NO_GLASS_SINCE, FR_INK_AT_EARLY, FR_GLASS_AT_EARLY, FR_BARE_WORDS, FR_TOO_MANY,
           FR_MERGED_GAP, FR_MERGED_MIDDLE, FR_SINCE_CUT, FR_SINCE_OUT, FR_SINCE_IN_LAYER, FR_TOO_MANY_AFTER, FR_N };
    const char *names[FR_N] = {"apart", "no glass before", "no glass since", "ink at the early state",
                               "glass at the early state", "bare words", "too many early states",
                               "ink in a merged early group's gap", "merged glass whose middle is at the early state",
                               "glass since cut to nothing", "glass since out of the window",
                               "glass since in a blur layer", "too many adaptive states before and after"};
    for (int v = 0; v < FR_N; v++) {
      int n = 0;
      if (v == FR_MERGED_GAP) {
        // (two capsules merged, 60 pt apart: one state, the group's bounds, the gap between them in it)
        for (int e = 0; e < 2; e++) {
          float *g = a + n++ * MB_INST;
          liquid_at(g, 10 + e * 100.0, 10, 40, 30, 15, -1, W, H, 0);
          g[23] = 4.0f;
        }
      } else {
        int early = v == FR_TOO_MANY ? MB_ADAPTIVE_MAX + 1 : (v == FR_NO_EARLY ? 0 : 1);
        for (int e = 0; e < early; e++) liquid_at(a + n++ * MB_INST, 10 + e * 2.0, 10, 40, 30, 15, -1 - e, W, H, 0);
        if (v == FR_NO_EARLY) rect_at(a + n++ * MB_INST, 10, 10, 40, 30, 0, 0.5, 0.5, 0.5, 0, W, H);
      }
      int32_t fl = n;
      rect_at(a + n++ * MB_INST, 0, 0, W, H, 0, 0.97, 0.97, 0.98, 0, W, H);
      if (v == FR_SINCE_IN_LAYER) {
        rect_at(a + n++ * MB_INST, 0, 380, W, 80, 14, 0, 0, 0, 0, W, H);
      }
      if (v == FR_MERGED_MIDDLE) {
        // (two capsules merged either side of the early glass: their bounds' middle where its state is)
        for (int e = 0; e < 2; e++) {
          float *g = a + n++ * MB_INST;
          liquid_at(g, e == 0 ? -40.0 : 90.0, 10, 30, 30, 15, -40, W, H, 0);
          g[23] = 4.0f;
        }
      } else if (v != FR_NO_GLASS_SINCE) {
        float *g = a + n++ * MB_INST;
        liquid_at(g, v == FR_GLASS_AT_EARLY ? 11 : 150, v == FR_GLASS_AT_EARLY ? 10 : 400, 40, 30, 15, -40, W, H, 0);
        if (v == FR_SINCE_CUT) { g[16] = g[17] = g[18] = g[19] = 0.0f; }
        if (v == FR_SINCE_OUT) { g[1] = 700.0f; }
      }
      if (v == FR_SINCE_IN_LAYER) rect_at(a + n++ * MB_INST, 0, 380, W, 80, 15, 0, 0, 0, 0, W, H);
      if (v == FR_TOO_MANY_AFTER)
        for (int e = 0; e < MB_ADAPTIVE_MAX; e++) liquid_at(a + n++ * MB_INST, 150 + e * 0.5, 450, 40, 30, 15, -50 - e, W, H, 0);
      float *ink = a + n++ * MB_INST;
      rect_at(ink, 160, 405, 16, 16, 11, 0.1, 0.1, 0.12, 0, W, H);
      ink[21] = v == FR_INK_AT_EARLY ? 30.0f : v == FR_MERGED_GAP ? 80.0f : 168.0f;
      ink[22] = v == FR_INK_AT_EARLY || v == FR_MERGED_GAP ? 25.0f : 413.0f;
      ink[23] = 18.0f;
      if (v == FR_BARE_WORDS) {
        ink[5] = 7.0f;
        ink[23] = -(8.0f * 4096.0f + 8.0f);
      }
      int ok = under_floor_ok(a, fl, n, NULL);
      int want = v == FR_APART || v == FR_NO_EARLY;
      CHECK(ok == want);
      if (ok != want) fprintf(stderr, "gles_render_test: floor_reads %s ok=%d\n", names[v], ok);
    }
    cur_w = saved_w;
    cur_h = saved_h;
    if (failed == f0) printf("gles_render: floor_reads ok\n");
  }

  // nav_exit_slide_profile: a chat leaving (351 x 805 pt; @3x in the long run, GLES_CHAT_PROFILE=1; @1x in CI): the root
  // page at rest, the chat at rest (each glass blurred once and kept), then 12 frames of the chat sliding out to the
  // right over the root page coming in (nav_exit_scene: each page's ground opaque, the root page cut to the strip it
  // shows, dimmed). Drawn from the same start with glass_shift_off and with each glass_shift_mode, pages put where the
  // slide has them and put on whole pixels (as the device's): printed, each slide frame's blurs, captures shown moved and
  // target resolves; and how frames with captures shown moved differ from those blurred anew. Locked: whole pixels
  // (MB_SHIFT_TEXELS) the chat's top bar not blurred again, every frame as blurred anew but where a capture's edge moved
  // (by 1 at most, llvmpipe's 8-bit blends), fractions of pixels not taken by it; any move (MB_SHIFT_ANY, the default)
  // under half the blurs and fewer target resolves, its error printed; the root page at rest again on whole pixels after
  // the slide shown from no slot moved, as blurred anew to the byte.
  SEG(nav_exit_slide) {
    int f0 = failed;
    double profile_t0 = now_ms();
    int long_run = getenv("GLES_CHAT_PROFILE") != NULL;
    const double SC = long_run ? 3.0 : 1.0;
    const int PW = (int)(CHAT_W * SC + 0.5), PH = (int)(CHAT_H * SC + 0.5);
    int save_fb_w = fb_w, save_fb_h = fb_h, save_off = offscreen;
    double save_w = cur_w, save_h = cur_h, save_sc = cur_scale;
    GLuint save_target = target_fb;
    GLuint own_tex = 0, own_fb = 0;
    glGenTextures(1, &own_tex);
    glBindTexture(GL_TEXTURE_2D, own_tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, PW, PH);
    glGenFramebuffers(1, &own_fb);
    glBindFramebuffer(GL_FRAMEBUFFER, own_fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, own_tex, 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    size_t bytes = (size_t)PW * PH * 4;
    unsigned char *anew[NAV_FRAMES], *anew_px[NAV_FRAMES];
    nav_stats off, off_px, tex, tex_px, any, off_nc;
    nav_exit_run(own_fb, PW, PH, SC, -1, 0.0, anew, NULL, &off, "off");
    // (the lookahead chain off: the same frames to the byte, more target resolves)
    lookahead_chain_off = 1;
    nav_exit_run(own_fb, PW, PH, SC, -1, 0.0, NULL, anew, &off_nc, "off_no_chain");
    lookahead_chain_off = 0;
    nav_exit_run(own_fb, PW, PH, SC, MB_SHIFT_TEXELS, 0.0, NULL, anew, &tex, "texels");
    nav_exit_run(own_fb, PW, PH, SC, MB_SHIFT_ANY, 0.0, NULL, anew, &any, "any");
    nav_exit_run(own_fb, PW, PH, SC, -1, SC, anew_px, NULL, &off_px, "px_off");
    nav_exit_run(own_fb, PW, PH, SC, MB_SHIFT_TEXELS, SC, NULL, anew_px, &tex_px, "px_texels");
    nav_stats_print("shift_off", &off, bytes);
    nav_stats_print("shift_off no_chain", &off_nc, bytes);
    nav_stats_print("shift_texels", &tex, bytes);
    nav_diff_print("shift_texels", &tex, bytes);
    nav_stats_print("shift_any", &any, bytes);
    nav_diff_print("shift_any", &any, bytes);
    nav_stats_print("whole_px shift_off", &off_px, bytes);
    nav_stats_print("whole_px shift_texels", &tex_px, bytes);
    nav_diff_print("whole_px shift_texels", &tex_px, bytes);
    // (each glass blurred once at rest: the root page's 4, the chat's 6)
    CHECK(off.rest_blurs[0] == 4 && off.rest_blurs[1] == 6);
    // whole pixels only (MB_SHIFT_TEXELS): fractions of a pixel never shown moved, the frames the same to the byte
    CHECK(tex.hits == 0 && tex.all_bytes == 0 && tex.blurs == off.blurs);
    // whole pixels: the chat's progressive blur at the top kept every frame (its back button and composer reach past its
    // edge into the root page under it, the root page's captures stay at the window's edge as it moves, and what the
    // spoiler at the foot blurs is cut by the window's edge as it goes: blurred anew); every pixel as blurred anew but
    // where a capture's edge moved
    CHECK(tex_px.hits >= NAV_SLIDE && tex_px.blurs + tex_px.hits == off_px.blurs);
    CHECK(tex_px.mid_max <= 1);
    // any move (the default): more kept (the root page's too), fewer target resolves; at rest again on whole pixels the
    // root page shown from nothing a fraction of a pixel off, the frame as blurred anew to the byte
    CHECK(any.hits > tex_px.hits && any.blurs + any.hits == off.blurs);
    // (target resolves: fewer than with neither the moves nor the lookahead chain; with the chain, blurring anew resolves
    // once a page, whereas a capture shown moved on the main path still updates its bare words' and adaptive state
    // there (veil, ad), a resolve of its own: to be batched into the pre-pass)
    CHECK(off_nc.all_bytes == 0 && off.resolves < off_nc.resolves);
    CHECK(any.blurs * 2 < off.blurs && any.resolves < off_nc.resolves);
    CHECK(any.end_hits == 0 && !any.end_diff && !tex.end_diff && !tex_px.end_diff);
    for (int fi = 0; fi < NAV_FRAMES; fi++) {
      free(anew[fi]);
      free(anew_px[fi]);
    }
    CHECK(feedback_loops == 0);
    CHECK(glGetError() == GL_NO_ERROR);
    glass_free();
    mb_render_trim();
    glDeleteFramebuffers(1, &own_fb);
    glDeleteTextures(1, &own_tex);
    fb_w = save_fb_w; fb_h = save_fb_h; cur_w = save_w; cur_h = save_h; cur_scale = save_sc; target_fb = save_target;
    offscreen = save_off;
    glBindFramebuffer(GL_FRAMEBUFFER, test_fb);
    if (failed == f0) printf("gles_render: nav_exit_slide_profile ok (%.0f ms)\n", now_ms() - profile_t0);
  }

  // glass_overlay_damage_parity: partial-frame vs cold-start whole-frame pixel parity on GLES3 (llvmpipe)
  // across warm hit, cold cache, eviction-pressure mixed miss+hit, and shared frosted glass with middle image/lens/layer.
  SEG(glass_overlay_damage) {
    int f0 = failed;
    double t0 = now_ms();
    const double W = 320.0, H = 230.0, SC = 2.0;
    const int PW = (int)(W * SC + 0.5), PH = (int)(H * SC + 0.5);
    const size_t nbytes = (size_t)PW * (size_t)PH * 4u;
    int save_fb_w = fb_w, save_fb_h = fb_h, save_off = offscreen, save_vhp = vhp, save_vy0 = vy0;
    double save_w = cur_w, save_h = cur_h, save_sc = cur_scale;
    GLuint save_target = target_fb;
    GLuint own_tex = 0, own_fb = 0;
    glGenTextures(1, &own_tex);
    glBindTexture(GL_TEXTURE_2D, own_tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, PW, PH);
    glGenFramebuffers(1, &own_fb);
    glBindFramebuffer(GL_FRAMEBUFFER, own_fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, own_tex, 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    if (!test_pic_tex) {
      static const uint8_t pic_px[4 * 4] = {
        40, 180, 90, 255,  220, 110, 40, 255,
        220, 110, 40, 255, 40, 180, 90, 255,
      };
      glGenTextures(1, &test_pic_tex);
      glBindTexture(GL_TEXTURE_2D, test_pic_tex);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, pic_px);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    }
    fb_w = PW; fb_h = PH; cur_w = W; cur_h = H; cur_scale = SC;
    vhp = PH; vy0 = 0; offscreen = 1; target_fb = own_fb;
    glBindFramebuffer(GL_FRAMEBUFFER, own_fb);
    current_draw_fb = own_fb;

    // A 30px top fade changes curve while the left stays linear. Pixel centers 7.5 and 22.5 sample 1/4 and 3/4.
    {
      float frame[MB_INST];
      rect_at(frame, 0, 0, 80, 72, 0, 1, 1, 1, 0, W, H);
      frame[53] = frame[57] = 15.0f;
      const int q1 = 4 * ((PH - 1 - 7) * PW + 48), q3 = 4 * ((PH - 1 - 22) * PW + 48);
      const int corner = 4 * ((PH - 1 - 7) * PW + 7);
      gl_adaptive_reset();
      canvas_lost();
      gl_dirty_add(0, 0, -1, -1);
      gl_present(frame, 1, 0, 0, 0);
      unsigned char *linear = pixels_of_fb(own_fb);
      frame[53] = -15.0f;
      cut[2] = cut[3] = 0;
      gl_dirty_add(0, 0, 80, 16);
      gl_present(frame, 1, 0, 0, 0);
      unsigned char *part = pixels_of_fb(own_fb);
      int sw = cut[2], sh = cut[3];
      canvas_lost();
      gl_dirty_add(0, 0, -1, -1);
      gl_present(frame, 1, 0, 0, 0);
      unsigned char *cold = pixels_of_fb(own_fb);
      int diff = max_pixel_diff(part, cold, nbytes);
      printf("smooth fades: linear=%d,%d smooth=%d,%d corner=%d scissor=%dx%d max_diff=%d\n",
             linear[q1], linear[q3], part[q1], part[q3], part[corner], sw, sh, diff);
      CHECK(sw > 0 && sw < PW && sh > 0 && sh < PH && diff == 0);
      CHECK(abs(linear[q1] - 64) <= 1 && abs(linear[q3] - 191) <= 1);
      // 1 - u^3 (4 - 3u), u = 1 - t: 255 * 0.26171875 = 66.7 at a quarter, 255 * 0.94921875 = 242.1 at three
      // quarters, and the linear left's quarter times the smooth top's in the corner (16.7)
      CHECK(abs(part[q1] - 67) <= 1 && abs(part[q3] - 242) <= 1 && abs(part[corner] - 17) <= 1);
      free(linear);
      free(part);
      free(cold);
    }

    // Progressive blur easing curves (Soft, EaseOut, Linear, EaseInOut) midpoint + Grab cache isolation.
    {
      const float scx = (float)PW / (float)W;
      const float scy = (float)PH / (float)H;
      const float box_w = 64.0f, box_h = 64.0f;
      int bw_px = (int)ceilf(box_w * scx);
      int bh_px = (int)ceilf(box_h * scy);
      if (bw_px > PW) bw_px = PW;
      if (bh_px > PH) bh_px = PH;
      float prog_inst[5 * MB_INST];
      memset(prog_inst, 0, sizeof prog_inst);
      int np = 0;
      rect_at(prog_inst + np++ * MB_INST, 0, 0, box_w, box_h, 0, 0, 0, 0, 0, W, H);
      float bw = box_w / 4.0f;
      float bh = box_h;
      float ecb[4][4] = {
        {0.0f, 0.0f, 0.0f, 0.0f},
        {0.0f, 0.0f, 0.58f, 1.0f},
        {0.0f, 0.0f, 1.0f, 1.0f},
        {0.42f, 0.0f, 0.58f, 1.0f},
      };
      for (int c = 0; c < 4; c++) {
        float *p = prog_inst + np++ * MB_INST;
        prog_top_at(p, c * bw, (c + 1) * bw, bh, -(801.0f + (float)c), W, H);
        p[7] = 16.0f;
        p[8] = 1.0f; p[9] = 1.0f; p[10] = 1.0f; p[11] = 1.0f;
        p[54] = bh; p[55] = bh;
        if (c > 0) {
          int qa1 = (int)floorf(ecb[c][0] * 2047.0f + 0.5f);
          int qb1 = (int)floorf(ecb[c][1] * 2047.0f + 0.5f);
          int qa2 = (int)floorf(ecb[c][2] * 2047.0f + 0.5f);
          int qb2 = (int)floorf(ecb[c][3] * 2047.0f + 0.5f);
          p[21] = (float)(qa1 * 2048 + qb1);
          p[22] = -2.0f;
          p[23] = (float)(qa2 * 2048 + qb2);
        }
      }
      glass_forget();
      canvas_lost();
      gl_dirty_add(0, 0, -1, -1);
      gl_present(prog_inst, np, 0, 0, 0);
      unsigned char *epx = pixels_of_fb(own_fb);
      int my = PH - 1 - (int)(bh * 0.5f * scy);
      int x0 = (int)(0.5f * bw * scx);
      int x1 = (int)(1.5f * bw * scx);
      int x2 = (int)(2.5f * bw * scx);
      int x3 = (int)(3.5f * bw * scx);
      int r_soft = epx[((size_t)my * PW + (size_t)x0) * 4];
      int r_eout = epx[((size_t)my * PW + (size_t)x1) * 4];
      int r_lin  = epx[((size_t)my * PW + (size_t)x2) * 4];
      int r_eio  = epx[((size_t)my * PW + (size_t)x3) * 4];
      // Cache isolation: draw EaseOut at (0, 0) immediately after Soft at (0, 0) without glass_forget().
      np = 0;
      rect_at(prog_inst + np++ * MB_INST, 0, 0, box_w, box_h, 0, 0, 0, 0, 0, W, H);
      float *iso = prog_inst + np++ * MB_INST;
      prog_top_at(iso, 0, bw, bh, -801.0f, W, H);
      iso[7] = 16.0f;
      iso[8] = 1.0f; iso[9] = 1.0f; iso[10] = 1.0f; iso[11] = 1.0f;
      iso[54] = bh; iso[55] = bh;
      iso[21] = (float)(0 * 2048 + 0);
      iso[22] = -2.0f;
      iso[23] = (float)((int)floorf(0.58f * 2047.0f + 0.5f) * 2048 + 2047);
      gl_dirty_add(0, 0, -1, -1);
      gl_present(prog_inst, np, 0, 0, 0);
      unsigned char *epx2 = pixels_of_fb(own_fb);
      int r_iso = epx2[((size_t)my * PW + (size_t)x0) * 4];
      printf("prog_easing midpoint: soft=%d ease_out=%d linear=%d ease_in_out=%d iso=%d\n",
             r_soft, r_eout, r_lin, r_eio, r_iso);
      CHECK(abs(r_soft - 134) <= 6);
      CHECK(abs(r_eout - 80) <= 6);
      CHECK(abs(r_lin - 126) <= 6);
      CHECK(abs(r_eio - 126) <= 6);
      CHECK(r_eout + 30 < r_soft);
      CHECK(abs(r_iso - r_eout) <= 2);
      free(epx);
      free(epx2);

      // Mutation-resistant pure-blur test: high-contrast stripes + transparent tint (alpha=0, sat=1.0),
      // same-coord same-tid HOT frame (no glass_forget) vs cold rebuild (64x64 box).
      float pure_inst[20 * MB_INST];
      unsigned char *ps = NULL, *ph = NULL, *pc = NULL;
      int max_hot_diff = 0, soft_vs_eout_px = 0, top_px = 0;
      for (int step = 0; step < 3; step++) {
        memset(pure_inst, 0, sizeof pure_inst);
        int pi = 0;
        rect_at(pure_inst + pi++ * MB_INST, 0, 0, box_w, box_h, 0, 1.0f, 1.0f, 1.0f, 0, W, H);
        for (int sy = 0; sy < (int)box_h && pi < 19; sy += 8) {
          int odd = (sy / 8) % 2;
          rect_at(pure_inst + pi++ * MB_INST, 0, (float)sy, box_w, 4.0f, 0,
                  odd ? 0.95f : 0.05f, odd ? 0.2f : 0.1f, odd ? 0.1f : 0.95f, 0, W, H);
        }
        float *pb = pure_inst + pi++ * MB_INST;
        prog_top_at(pb, 0, box_w, box_h, -820.0f, W, H);
        pb[6] = 1.0f; pb[7] = 18.0f;
        pb[8] = 0.0f; pb[9] = 0.0f; pb[10] = 0.0f; pb[11] = 0.0f;
        pb[54] = box_h; pb[55] = box_h;
        if (step >= 1) {
          pb[21] = 0.0f;
          pb[22] = -2.0f;
          pb[23] = (float)((int)floorf(0.58f * 2047.0f + 0.5f) * 2048 + 2047);
        }
        if (step == 0 || step == 2) {
          glass_forget();
          canvas_lost();
        }
        gl_dirty_add(0, 0, -1, -1);
        gl_present(pure_inst, pi, 0, 0, 0);
        if (step == 0) ps = pixels_of_fb(own_fb);
        else if (step == 1) ph = pixels_of_fb(own_fb);
        else pc = pixels_of_fb(own_fb);
      }
      for (int y = PH - bh_px; y < PH; y++) {
        for (int x = 0; x < bw_px; x++) {
          int o = (y * PW + x) * 4;
          for (int ch = 0; ch < 3; ch++) {
            int d = abs((int)ph[o + ch] - (int)pc[o + ch]);
            if (d > max_hot_diff) max_hot_diff = d;
          }
          if (abs((int)ps[o] - (int)pc[o]) > 2 || abs((int)ps[o + 1] - (int)pc[o + 1]) > 2 ||
              abs((int)ps[o + 2] - (int)pc[o + 2]) > 2) {
            soft_vs_eout_px++;
            if (y >= PH - bh_px / 4) top_px++;
          }
        }
      }
      printf("prog_easing pure_blur: max_hot_vs_cold=%d soft_vs_eout_px=%d\n", max_hot_diff, soft_vs_eout_px);
      CHECK(max_hot_diff <= 1);
      CHECK(soft_vs_eout_px > 200);
      printf("band pure top=%d total=%d\n", top_px, soft_vs_eout_px);
      CHECK(top_px > 200);
      free(ps); free(ph); free(pc);

      // Single-coord hot cache mutation kill: pre-warm Linear (0,0,1,1), mutate one coord at a time
      // without glass_forget(), assert hot vs cold max_diff <= 1 and diff vs Linear > 200 px (64x64 box).
      {
        const float scb[4][4] = {
          {1.0f, 0.0f, 1.0f, 1.0f},
          {0.0f, 1.0f, 1.0f, 1.0f},
          {0.0f, 0.0f, 0.0f, 1.0f},
          {0.0f, 0.0f, 1.0f, 0.0f},
        };
        const char *slbl[4] = {"x1", "y1", "x2", "y2"};
        unsigned char *plin = NULL;
        for (int k = -1; k < 4; k++) {
          unsigned char *sh = NULL, *sc = NULL;
          for (int step = 0; step < (k < 0 ? 1 : 3); step++) {
            float x1 = 0.0f, y1 = 0.0f, x2 = 1.0f, y2 = 1.0f;
            if (k >= 0 && step >= 1) {
              x1 = scb[k][0]; y1 = scb[k][1]; x2 = scb[k][2]; y2 = scb[k][3];
            }
            memset(pure_inst, 0, sizeof pure_inst);
            int pi = 0;
            rect_at(pure_inst + pi++ * MB_INST, 0, 0, box_w, box_h, 0, 1.0f, 1.0f, 1.0f, 0, W, H);
            for (int sy = 0; sy < (int)box_h && pi < 19; sy += 8) {
              int odd = (sy / 8) % 2;
              rect_at(pure_inst + pi++ * MB_INST, 0, (float)sy, box_w, 4.0f, 0,
                      odd ? 0.95f : 0.05f, odd ? 0.2f : 0.1f, odd ? 0.1f : 0.95f, 0, W, H);
            }
            float *pb = pure_inst + pi++ * MB_INST;
            prog_top_at(pb, 0, box_w, box_h, -822.0f, W, H);
            pb[6] = 1.0f; pb[7] = 18.0f;
            pb[8] = 0.0f; pb[9] = 0.0f; pb[10] = 0.0f; pb[11] = 0.0f;
            pb[54] = box_h; pb[55] = box_h;
            pb[21] = (float)((int)floorf(x1 * 2047.0f + 0.5f) * 2048 + (int)floorf(y1 * 2047.0f + 0.5f));
            pb[22] = -2.0f;
            pb[23] = (float)((int)floorf(x2 * 2047.0f + 0.5f) * 2048 + (int)floorf(y2 * 2047.0f + 0.5f));
            if (step == 0 || step == 2) { glass_forget(); canvas_lost(); }
            gl_dirty_add(0, 0, -1, -1);
            gl_present(pure_inst, pi, 0, 0, 0);
            if (k < 0) plin = pixels_of_fb(own_fb);
            else if (step == 1) sh = pixels_of_fb(own_fb);
            else if (step == 2) sc = pixels_of_fb(own_fb);
          }
          if (k >= 0) {
            int md = 0, ldp = 0, lin_top = 0;
            for (int y = PH - bh_px; y < PH; y++) {
              for (int x = 0; x < bw_px; x++) {
                int o = (y * PW + x) * 4;
                for (int ch = 0; ch < 3; ch++) {
                  int d = abs((int)sh[o + ch] - (int)sc[o + ch]);
                  if (d > md) md = d;
                }
                if (abs((int)plin[o] - (int)sc[o]) > 2 || abs((int)plin[o + 1] - (int)sc[o + 1]) > 2 ||
                    abs((int)plin[o + 2] - (int)sc[o + 2]) > 2) {
                  ldp++;
                  if (y >= PH - bh_px / 4) lin_top++;
                }
              }
            }
            printf("prog_easing single_coord[%s]: max_hot_vs_cold=%d lin_diff_px=%d\n", slbl[k], md, ldp);
            CHECK(md <= 1);
            CHECK(ldp > 200);
            printf("band %s top=%d total=%d\n", slbl[k], lin_top, ldp);
            CHECK(lin_top > 200);
            free(sh); free(sc);
          }
        }
        free(plin);
      }

      // Full-res (rim_edge = 0.000001 disables lifts) transparent pure blur: Soft vs EaseOut must differ > 200 px.
      {
        unsigned char *fs_soft = NULL, *fs_eout = NULL;
        for (int s = 0; s < 2; s++) {
          memset(pure_inst, 0, sizeof pure_inst);
          int pi = 0;
          rect_at(pure_inst + pi++ * MB_INST, 0, 0, box_w, box_h, 0, 1.0f, 1.0f, 1.0f, 0, W, H);
          for (int sy = 0; sy < (int)box_h && pi < 19; sy += 8) {
            int odd = (sy / 8) % 2;
            rect_at(pure_inst + pi++ * MB_INST, 0, (float)sy, box_w, 4.0f, 0,
                    odd ? 0.95f : 0.05f, odd ? 0.2f : 0.1f, odd ? 0.1f : 0.95f, 0, W, H);
          }
          float *pb = pure_inst + pi++ * MB_INST;
          prog_top_at(pb, 0, box_w, box_h, -823.0f, W, H);
          pb[6] = 1.0f; pb[7] = 18.0f;
          pb[8] = 0.0f; pb[9] = 0.0f; pb[10] = 0.0f; pb[11] = 0.0f;
          pb[12] = 0.000001f; // rim_edge disables lifts -> tests full-res PFS curve directly
          pb[54] = box_h; pb[55] = box_h;
          if (s == 1) {
            pb[21] = 0.0f;
            pb[22] = -2.0f;
            pb[23] = (float)((int)floorf(0.58f * 2047.0f + 0.5f) * 2048 + 2047);
          }
          glass_forget();
          canvas_lost();
          gl_dirty_add(0, 0, -1, -1);
          gl_present(pure_inst, pi, 0, 0, 0);
          if (s == 0) fs_soft = pixels_of_fb(own_fb);
          else fs_eout = pixels_of_fb(own_fb);
        }
        int fs_diff = 0;
        for (int y = PH - bh_px; y < PH; y++) {
          for (int x = 0; x < bw_px; x++) {
            int o = (y * PW + x) * 4;
            if (abs((int)fs_soft[o] - (int)fs_eout[o]) > 2 ||
                abs((int)fs_soft[o + 1] - (int)fs_eout[o + 1]) > 2 ||
                abs((int)fs_soft[o + 2] - (int)fs_eout[o + 2]) > 2) {
              fs_diff++;
            }
          }
        }
        printf("prog_easing fullres_pure_blur: diff_px=%d\n", fs_diff);
        CHECK(fs_diff > 200);
        free(fs_soft); free(fs_eout);
      }

      // Near-tail smoothstep(0, 0.04, r) parity: CubicBezier(1,0,1,0) half-res (rim=0, lifts) vs full-res (rim=0.000001).
      {
        unsigned char *t_half = NULL, *t_full = NULL;
        for (int s = 0; s < 2; s++) {
          float ti[2 * MB_INST];
          memset(ti, 0, sizeof ti);
          rect_at(ti, 0, 0, 16.0f, (float)H, 0, 0, 0, 0, 0, W, H);
          float *tp = ti + MB_INST;
          prog_top_at(tp, 0, 16.0f, (float)H, -824.0f, W, H);
          tp[6] = 1.0f; tp[7] = 16.0f;
          tp[8] = 1.0f; tp[9] = 1.0f; tp[10] = 1.0f; tp[11] = 1.0f;
          tp[21] = (float)(2047 * 2048 + 0); // (1, 0)
          tp[22] = -2.0f;
          tp[23] = (float)(2047 * 2048 + 0); // (1, 0)
          if (s == 1) tp[12] = 0.000001f;
          tp[54] = (float)H; tp[55] = (float)H;
          glass_forget();
          canvas_lost();
          gl_dirty_add(0, 0, -1, -1);
          gl_present(ti, 2, 0, 0, 0);
          if (s == 0) t_half = pixels_of_fb(own_fb);
          else t_full = pixels_of_fb(own_fb);
        }
        int tx = (int)(8.0f * scx);
        int ty = 2;
        int rh = t_half[((size_t)ty * PW + (size_t)tx) * 4];
        int rf = t_full[((size_t)ty * PW + (size_t)tx) * 4];
        printf("prog_easing near_tail(y=%d): half=%d full=%d\n", ty, rh, rf);
        CHECK(abs(rh - rf) <= 2);
        CHECK(rh <= 25 && rf <= 25);
        free(t_half); free(t_full);
      }
    }

    // A picture (kind 4) fades smoothly on the same curve as a box, dithered alike: a white picture is byte for byte
    // the white box, its levels spread across a 16px row at a quarter and never moved where the fade is whole.
    {
      if (!test_white_pic_tex) {
        static const uint8_t white_px[4] = {255, 255, 255, 255};
        glGenTextures(1, &test_white_pic_tex);
        glBindTexture(GL_TEXTURE_2D, test_white_pic_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white_px);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      }
      float box[MB_INST], pic[MB_INST];
      rect_at(box, 0, 0, 80, 72, 0, 1, 1, 1, 0, W, H);
      rect_at(pic, 0, 0, 80, 72, 4, 1, 1, 1, 41, W, H);
      pic[14] = pic[15] = 1.0f;
      box[53] = pic[53] = -15.0f;
      gl_adaptive_reset();
      canvas_lost();
      gl_dirty_add(0, 0, -1, -1);
      gl_present(box, 1, 0, 0, 0);
      unsigned char *bpx = pixels_of_fb(own_fb);
      canvas_lost();
      gl_dirty_add(0, 0, -1, -1);
      gl_present(pic, 1, 0, 0, 0);
      unsigned char *ppx = pixels_of_fb(own_fb);
      // inside the picture, away from its own anti-aliased edges (2 px), over the fade and past it
      int diff = 0, lo = 255, hi = 0, sum = 0, whole = 1;
      for (int y = 0; y < 60; y++)
        for (int x = 2; x < 158; x++) {
          int i = 4 * ((PH - 1 - y) * PW + x);
          int d = abs((int)ppx[i] - (int)bpx[i]);
          if (d > diff) diff = d;
          if (y >= 30 && ppx[i] != 255) whole = 0;
        }
      for (int x = 32; x < 48; x++) {
        int v = ppx[4 * ((PH - 1 - 7) * PW + x)];
        if (v < lo) lo = v;
        if (v > hi) hi = v;
        sum += v;
      }
      printf("smooth picture fade: box_diff=%d quarter=%d..%d sum=%d whole=%d\n", diff, lo, hi, sum, whole);
      CHECK(diff == 0 && whole && lo < hi && lo >= 65 && hi <= 68 && abs(sum * 256 - 255 * 67 * 16) <= 2 * 256);
      free(bpx);
      free(ppx);
    }

    // A dark picture with a light 0.5pt edge it took in (view_host.pion picture_take_ring: p.z its width, col.rgb its
    // colour, pad.y its alpha), on white: drawn as one pass its edge is cut once, nothing from the border's middle out
    // darker than the border; the picture under a ring of its own (two passes of one edge, a (1 - a) of the picture
    // left there) shows the dark rim it takes away. A translucent border over it shows nothing of the ground inside.
    {
      if (!test_dark_pic_tex) {
        static const uint8_t dark_px[4] = {40, 44, 47, 255};
        glGenTextures(1, &test_dark_pic_tex);
        glBindTexture(GL_TEXTURE_2D, test_dark_pic_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, dark_px);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      }
      const double bx = 20, by = 20, bw = 120, bh = 90, rad = 16, ew = 0.5;
      const int floor_rgb[3] = {223, 224, 226};
      float two[3 * MB_INST], one[2 * MB_INST];
      for (int pass = 0; pass < 3; pass++) {
        // (0: the picture under a ring of its own; 1: the edge taken in, opaque; 2: taken in, translucent)
        float *g = pass == 0 ? two : one;
        rect_at(g, 0, 0, W, H, 0, 1, 1, 1, 0, W, H);
        float *pic = g + MB_INST;
        rect_at(pic, bx, by, bw, bh, 4, 1, 1, 1, 42, W, H);
        pic[14] = pic[15] = 1.0f;
        pic[4] = pic[36] = pic[37] = pic[38] = pic[39] = (float)rad;
        int n = 2;
        if (pass == 0) {
          float *ring = g + 2 * MB_INST;
          rect_at(ring, bx, by, bw, bh, 0, 0, 0, 0, 0, W, H);
          ring[11] = 0.0f;
          ring[4] = ring[36] = ring[37] = ring[38] = ring[39] = (float)rad;
          ring[6] = (float)ew;
          ring[12] = 223.0f / 255.0f; ring[13] = 224.0f / 255.0f; ring[14] = 226.0f / 255.0f; ring[15] = 1.0f;
          n = 3;
        } else {
          pic[6] = (float)ew;
          pic[8] = pass == 1 ? 223.0f / 255.0f : 26.0f / 255.0f;
          pic[9] = pass == 1 ? 224.0f / 255.0f : 27.0f / 255.0f;
          pic[10] = pass == 1 ? 226.0f / 255.0f : 29.0f / 255.0f;
          pic[21] = pass == 1 ? 1.0f : 38.0f / 255.0f;
        }
        gl_adaptive_reset();
        canvas_lost();
        gl_dirty_add(0, 0, -1, -1);
        gl_present(g, n, 0, 0, 0);
        unsigned char *px = pixels_of_fb(own_fb);
        double s = (double)PW / W;
        int dark = 0, lo = 255, centre_ok = 0;
        for (int y = 0; y < PH; y++)
          for (int x = 0; x < PW; x++) {
            double sd = sq_sd((x + 0.5) / s - (bx + bw * 0.5), (y + 0.5) / s - (by + bh * 0.5), bw * 0.5, bh * 0.5, rad) * s;
            if (sd < -ew * s + 0.5 || sd > 2.0) continue;
            int i = 4 * ((PH - 1 - y) * PW + x);
            for (int ch = 0; ch < 3; ch++) {
              if (px[i + ch] < lo) lo = px[i + ch];
              if (pass != 2 && px[i + ch] < floor_rgb[ch] - 1) dark++;
            }
          }
        int ci = 4 * ((PH - 1 - (int)((by + bh * 0.5) * s)) * PW + (int)((bx + bw * 0.5) * s));
        centre_ok = px[ci] == 40 && px[ci + 1] == 44 && px[ci + 2] == 47;
        printf("picture took its edge in (pass %d, %s): outer_dark=%d outer_min=%d centre=%d,%d,%d\n", pass,
               pass == 0 ? "two passes" : pass == 1 ? "one pass" : "translucent", dark, lo, px[ci], px[ci + 1], px[ci + 2]);
        CHECK(centre_ok);
        if (pass == 0) CHECK(dark > 0 && lo < 200);
        if (pass == 1) CHECK(dark == 0 && lo >= 222);
        // (translucent: nothing there darker than the border over the picture, 26 at 0.149 over 40: 37.9)
        if (pass == 2) CHECK(lo >= 37);
        free(px);
      }
    }

    // Build the 320x230 @2x scene matching the Metal overlay damage test.
    float sc[48 * MB_INST];
    int sn = 0;
    rect_at(sc + sn * MB_INST, 0, 0, W, H, 0, 0.96, 0.96, 0.96, 0, W, H);
    sn++;
    for (int i = 0; i < 24; i++) {
      double yy = 8.0 + i * 34.0;
      if (yy > H + 40.0 || yy < -40.0) continue;
      int me = (i % 3 == 0);
      double bw = 90.0 + (i * 41) % (int)(W * 0.5);
      float *d = sc + sn * MB_INST;
      rect_at(d, me ? W - bw - 10.0 : 10.0, yy, bw, 26.0, 0,
              me ? 0.1 : 0.85, me ? 0.45 : 0.85, me ? 0.95 : 0.9, 0, W, H);
      d[4] = d[36] = d[37] = d[38] = d[39] = 12.0f;
      sn++;
    }
    // Progressive frosted band (-31)
    float *band = sc + sn * MB_INST;
    rect_at(band, 0, 158, W, 60, 5, 0.9, 0.9, 0.95, -31, W, H);
    band[4] = band[36] = band[37] = band[38] = band[39] = 10.0f;
    band[6] = 1.0f; band[7] = 5.0f; band[11] = 0.35f; band[15] = 1.0f;
    band[22] = -1.0f; band[52] = 158.0f; band[53] = 60.0f;
    sn++;
    // Liquid glass capsule (-32)
    float *cap = sc + sn * MB_INST;
    rect_at(cap, 55, 145, 190, 40, 6, 1.0, 1.0, 1.0, -32, W, H);
    cap[4] = cap[36] = cap[37] = cap[38] = cap[39] = 20.0f;
    cap[6] = 1.0f; cap[7] = 3.0f; cap[11] = 0.404f; cap[14] = -1.0f; cap[15] = 1.0f; cap[21] = 4.0f;
    sn++;
    // Cursor drawn strictly above both glasses
    float *cursor = sc + sn * MB_INST;
    rect_at(cursor, 90, 154, 2, 18, 0, 0.06, 0.18, 0.92, 0, W, H);
    sn++;

    gl_set_fixed_dt(1.0 / 60.0);
    for (int mode = 0; mode < 3; mode++) {
      glass_forget();
      gl_adaptive_reset();
      canvas_lost();
      gl_dirty_add(0, 0, -1, -1);
      gl_present(sc, sn, 0.96, 0.96, 0.96);
      glFinish();
      if (mode == 1) glass_forget();
      if (mode == 2) {
        // Force eviction pressure: earlier group (-31) misses while later group (-32) hits as the oldest slot.
        for (int i = 0; i < MB_GLASS_SLOTS; i++) {
          if (slots[i].tid == -31) slots[i].valid = 0;
          slots[i].used = slots[i].tid == -32 ? 0 : slots_clock + 1;
        }
      }
      cursor[8] = 1.0f - cursor[8];
      int b0 = blurs_made;
      cut[0] = cut[1] = cut[2] = cut[3] = 0;
      gl_dirty_add(88, 152, 6, 22);
      gl_present(sc, sn, 0.96, 0.96, 0.96);
      glFinish();
      int blurred = blurs_made - b0;
      int sc_w = cut[2], sc_h = cut[3];
      unsigned char *part_px = pixels_of_fb(own_fb);

      glass_forget();
      gl_adaptive_reset();
      canvas_lost();
      gl_dirty_add(0, 0, -1, -1);
      gl_present(sc, sn, 0.96, 0.96, 0.96);
      glFinish();
      unsigned char *cold_px = pixels_of_fb(own_fb);

      int diff_px = 0;
      for (int p = 0; p < PW * PH; p++) {
        if (memcmp(part_px + 4 * p, cold_px + 4 * p, 4) != 0) diff_px++;
      }
      printf("gles glass overlay %s: scissor %dx%d, blurs %d, pixels different %d/%d\n",
             mode == 0 ? "hit" : mode == 1 ? "cold" : "mixed", sc_w, sc_h, blurred, diff_px, PW * PH);
      CHECK(blurred == (mode == 0 ? 0 : mode == 1 ? 2 : 1));
      CHECK(mode == 0 ? (sc_w == 14 && sc_h == 46) : sc_w == PW);
      CHECK(diff_px == 0);
      free(part_px);
      free(cold_px);
    }

    // Shared frosted glass (-1) with middle kind-4 picture vs kind-8 lens vs kind-14/15 blur layer.
    const int kinds[3] = {4, 8, 14};
    for (int ki = 0; ki < 3; ki++) {
      int k = kinds[ki];
      float sh[48 * MB_INST];
      int n = 0;
      rect_at(sh + n * MB_INST, 0, 0, W, H, 0, 0.96, 0.96, 0.96, 0, W, H);
      n++;
      for (int i = 0; i < 24; i++) {
        double yy = 8.0 + i * 34.0;
        if (yy > H + 40.0 || yy < -40.0) continue;
        int me = (i % 3 == 0);
        double bw = 90.0 + (i * 41) % (int)(W * 0.5);
        float *d = sh + n * MB_INST;
        rect_at(d, me ? W - bw - 10.0 : 10.0, yy, bw, 26.0, 0,
                me ? 0.1 : 0.85, me ? 0.45 : 0.85, me ? 0.95 : 0.9, 0, W, H);
        d[4] = d[36] = d[37] = d[38] = d[39] = 12.0f;
        n++;
      }
      float *g1 = sh + n * MB_INST;
      rect_at(g1, 55, 145, 190, 40, 5, 0.9, 0.9, 0.95, -1, W, H);
      g1[4] = g1[36] = g1[37] = g1[38] = g1[39] = 10.0f;
      g1[6] = 1.0f; g1[7] = 3.0f; g1[11] = 0.35f; g1[15] = 1.0f;
      n++;
      float *mid = sh + n * MB_INST;
      rect_at(mid, 50, 50, 2, 2, k, 1.0, 1.0, 1.0, k == 4 ? 1 : 0, W, H);
      if (k == 4) {
        mid[12] = 0.0f; mid[13] = 0.0f; mid[14] = 1.0f; mid[15] = 1.0f;
        n++;
      } else if (k == 8) {
        mid[12] = 1.0f;
        n++;
        rect_at(sh + n * MB_INST, 50, 50, 2, 2, 0, 1.0, 1.0, 1.0, 0, W, H);
        n++;
      } else {
        mid[6] = 1.0f;
        n++;
        rect_at(sh + n * MB_INST, 50, 50, 2, 2, 15, 1.0, 1.0, 1.0, 0, W, H);
        n++;
      }
      float *cur = sh + n * MB_INST;
      rect_at(cur, 90, 154, 2, 18, 0, 0.1, 0.2, 0.4, 0, W, H);
      n++;
      float *g2 = sh + n * MB_INST;
      rect_at(g2, 90, 155, 80, 20, 5, 0.9, 0.9, 0.95, -1, W, H);
      g2[4] = g2[36] = g2[37] = g2[38] = g2[39] = 10.0f;
      g2[6] = 1.0f; g2[7] = 3.0f; g2[11] = 0.35f; g2[15] = 1.0f;
      n++;

      glass_forget();
      gl_adaptive_reset();
      canvas_lost();
      int b0 = blurs_made;
      gl_dirty_add(0, 0, -1, -1);
      gl_present(sh, n, 0.96, 0.96, 0.96);
      glFinish();
      int warm_blurs = blurs_made - b0;

      cur[8] = 0.95f;
      int b1 = blurs_made;
      cut[0] = cut[1] = cut[2] = cut[3] = 0;
      gl_dirty_add(88, 152, 6, 22);
      gl_present(sh, n, 0.96, 0.96, 0.96);
      glFinish();
      int part_blurs = blurs_made - b1;
      int sc_w = cut[2], sc_h = cut[3];
      unsigned char *part_px = pixels_of_fb(own_fb);

      glass_forget();
      gl_adaptive_reset();
      canvas_lost();
      gl_dirty_add(0, 0, -1, -1);
      gl_present(sh, n, 0.96, 0.96, 0.96);
      glFinish();
      unsigned char *cold_px = pixels_of_fb(own_fb);

      int diff_px = 0;
      for (int p = 0; p < PW * PH; p++) {
        if (memcmp(part_px + 4 * p, cold_px + 4 * p, 4) != 0) diff_px++;
      }
      printf("gles shared glass, kind %d: warm blurs %d, partial scissor %dx%d, new blurs %d, pixels different %d/%d\n",
             k, warm_blurs, sc_w, sc_h, part_blurs, diff_px, PW * PH);
      CHECK(warm_blurs == (k == 4 ? 1 : 2));
      CHECK(part_blurs == (k == 4 ? 0 : 1));
      CHECK(k == 4 ? (sc_w == 14 && sc_h == 46) : (sc_w == 210 && sc_h == 90));
      CHECK(diff_px == 0);
      free(part_px);
      free(cold_px);
    }

    (void)nbytes;
    gl_set_fixed_dt(0.0);
    CHECK(feedback_loops == 0);
    CHECK(glGetError() == GL_NO_ERROR);
    glass_free();
    mb_render_trim();
    glDeleteFramebuffers(1, &own_fb);
    glDeleteTextures(1, &own_tex);
    fb_w = save_fb_w; fb_h = save_fb_h; cur_w = save_w; cur_h = save_h; cur_scale = save_sc;
    vhp = save_vhp; vy0 = save_vy0; target_fb = save_target; offscreen = save_off;
    glBindFramebuffer(GL_FRAMEBUFFER, test_fb);
    current_draw_fb = test_fb;
    if (failed == f0) printf("gles_render: glass_overlay_damage_parity ok (%.0f ms)\n", now_ms() - t0);
  }

  // shape_atlas_and_quad: verify kind 11 monochrome A8 atlas tile sampling and kind 18 convex quad
  // with zero-seam interior diagonal (aa_mask exterior bits=1, shared diagonal bit=0).
  SEG(shape_atlas_quad) {
    int f0 = failed;
    unsigned char a8[16 * 16];
    for (int py = 0; py < 16; py++)
      for (int px = 0; px < 16; px++)
        a8[py * 16 + px] = (px >= 2 && px < 14 && py >= 2 && py < 14) ? 255 : 0;
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glBindTexture(GL_TEXTURE_2D_ARRAY, atlas);
    gl_atlas_sub(0, 64, 64, 16, 16, a8);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    float sc[4 * MB_INST];
    int sn = 0;
    // kind 11 atlas shape tile at (10, 10) size (8, 8) at 2x (= 16x16 px) in pure red
    rect_at(sc + sn * MB_INST, 10, 10, 8, 8, 11, 1.0, 0.0, 0.0, 0, 150.0, 300.0);
    sc[sn * MB_INST + 12] = 64.0f;
    sc[sn * MB_INST + 13] = 64.0f;
    sc[sn * MB_INST + 14] = 16.0f;
    sc[sn * MB_INST + 15] = 16.0f;
    sn++;
    // kind 18: square (40, 10)-(80, 50) split into two triangles along diagonal (40,10)-(80,50)
    // Tri 1 (CW in Y-down): (0,0) -> (1,0) -> (1,1), exterior edges 0,1 (mask = 3), interior edge 2..3 (bit 2,3 = 0)
    rect_at(sc + sn * MB_INST, 40, 10, 40, 40, 18, 0.0, 0.0, 1.0, 0, 150.0, 300.0);
    sc[sn * MB_INST + 4] = 3.0f;
    sc[sn * MB_INST + 12] = 0.0f; sc[sn * MB_INST + 13] = 0.0f;
    sc[sn * MB_INST + 14] = 1.0f; sc[sn * MB_INST + 15] = 0.0f;
    sc[sn * MB_INST + 36] = 1.0f; sc[sn * MB_INST + 37] = 1.0f;
    sc[sn * MB_INST + 38] = 1.0f; sc[sn * MB_INST + 39] = 1.0f;
    sn++;
    // Tri 2 (CW in Y-down): (0,0) -> (1,1) -> (0,1), exterior edges 1,2 (mask = 6), interior edge 0 (bit 0 = 0)
    rect_at(sc + sn * MB_INST, 40, 10, 40, 40, 18, 0.0, 0.0, 1.0, 0, 150.0, 300.0);
    sc[sn * MB_INST + 4] = 6.0f;
    sc[sn * MB_INST + 12] = 0.0f; sc[sn * MB_INST + 13] = 0.0f;
    sc[sn * MB_INST + 14] = 1.0f; sc[sn * MB_INST + 15] = 1.0f;
    sc[sn * MB_INST + 36] = 0.0f; sc[sn * MB_INST + 37] = 1.0f;
    sc[sn * MB_INST + 38] = 0.0f; sc[sn * MB_INST + 39] = 1.0f;
    sn++;
    // Black right semicircle on white, centred at (112, 32).
    float *arc = sc + sn++ * MB_INST;
    rect_at(arc, 80, 0, 64, 64, 10, 0, 0, 0, 0, 150, 300);
    arc[4] = 2.0f; arc[6] = 2.0f;
    arc[12] = arc[14] = 1.0f;
    arc[36] = arc[37] = 32.0f; arc[38] = 20.0f;
    gl_present(sc, sn, 1.0, 1.0, 1.0);
    unsigned char *px = pixels_of_fb(test_fb);
    CHECK(px[4 * ((fb_h - 1 - 64) * fb_w + 264)] == 0);
    CHECK(px[4 * ((fb_h - 1 - 64) * fb_w + 184)] == 255);
    CHECK(px[4 * ((fb_h - 1 - 24) * fb_w + 222)] == 0);
    // Check kind 11 center at (14, 14) pt = (28, 28) px (remember GL y is flipped in pixels_of_fb)
    int k11_y = fb_h - 1 - 28;
    int k11_off = (k11_y * fb_w + 28) * 4;
    CHECK(px[k11_off + 0] > 245 && px[k11_off + 1] < 10 && px[k11_off + 2] < 10);
    // Check kind 18 interior diagonal from (45,15) to (75,45) pt = (90,30) to (150,90) px: zero seam (solid blue)
    int seam_drop = 0;
    for (int d = 4; d <= 36; d++) {
      int dx = (40 + d) * 2;
      int dy = fb_h - 1 - (10 + d) * 2;
      int off = (dy * fb_w + dx) * 4;
      if (px[off + 0] > 5 || px[off + 2] < 250) seam_drop++;
    }
    CHECK(seam_drop == 0);
    free(px);
    CHECK(glGetError() == GL_NO_ERROR);
    if (failed == f0) printf("gles_render: shape_atlas_and_quad ok\n");
  }

  // shape_kind11_linear_gradient: verify kind 11 GPU linear gradient fill (red->blue, fade-to-transparent, solid regression).
  SEG(shape_kind11_gradient) {
    int f0 = failed;
    unsigned char a8[32 * 32];
    memset(a8, 255, sizeof a8);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glBindTexture(GL_TEXTURE_2D_ARRAY, atlas);
    gl_atlas_sub(0, 96, 64, 32, 32, a8);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    float sc[3 * MB_INST];
    int sn = 0;
    // 0: solid red kind 11 at (10, 10) size (16, 16) at 2x (= 32x32 px)
    rect_at(sc + sn * MB_INST, 10, 10, 16, 16, 11, 1.0, 0.0, 0.0, 0, 150.0, 300.0);
    sc[sn * MB_INST + 12] = 96.0f; sc[sn * MB_INST + 13] = 64.0f;
    sc[sn * MB_INST + 14] = 32.0f; sc[sn * MB_INST + 15] = 32.0f;
    sn++;
    // 1: vertical linear gradient kind 11 (red -> blue) at (40, 10) size (16, 16)
    rect_at(sc + sn * MB_INST, 40, 10, 16, 16, 11, 1.0, 0.0, 0.0, 0, 150.0, 300.0);
    sc[sn * MB_INST + 12] = 96.0f; sc[sn * MB_INST + 13] = 64.0f;
    sc[sn * MB_INST + 14] = 32.0f; sc[sn * MB_INST + 15] = 32.0f;
    sc[sn * MB_INST + 20] = 0.0f; sc[sn * MB_INST + 21] = 0.0f; sc[sn * MB_INST + 22] = 1.0f; sc[sn * MB_INST + 23] = 0.0f;
    sc[sn * MB_INST + 36] = 0.0f; sc[sn * MB_INST + 37] = 0.0f; sc[sn * MB_INST + 38] = 1.0f; sc[sn * MB_INST + 39] = 1.0f;
    sn++;
    // 2: vertical linear gradient kind 11 (blue a=1 -> blue a=0) over white at (70, 10) size (16, 16)
    rect_at(sc + sn * MB_INST, 70, 10, 16, 16, 11, 0.0, 0.0, 1.0, 0, 150.0, 300.0);
    sc[sn * MB_INST + 12] = 96.0f; sc[sn * MB_INST + 13] = 64.0f;
    sc[sn * MB_INST + 14] = 32.0f; sc[sn * MB_INST + 15] = 32.0f;
    sc[sn * MB_INST + 20] = 0.0f; sc[sn * MB_INST + 21] = 0.0f; sc[sn * MB_INST + 22] = 1.0f; sc[sn * MB_INST + 23] = 0.0f;
    sc[sn * MB_INST + 36] = 0.0f; sc[sn * MB_INST + 37] = 0.0f; sc[sn * MB_INST + 38] = 1.0f; sc[sn * MB_INST + 39] = 0.0f;
    sn++;
    gl_present(sc, sn, 1.0, 1.0, 1.0);
    unsigned char *px = pixels_of_fb(test_fb);
    // 0: solid red center at (18, 18) pt = (36, 36) px
    {
      int off = ((fb_h - 1 - 36) * fb_w + 36) * 4;
      CHECK(px[off + 0] > 245 && px[off + 1] < 10 && px[off + 2] < 10);
    }
    // 1: red->blue gradient at x=48 pt (96 px), y=11/18/25 pt (22/36/50 px)
    {
      int top = ((fb_h - 1 - 22) * fb_w + 96) * 4;
      int mid = ((fb_h - 1 - 36) * fb_w + 96) * 4;
      int bot = ((fb_h - 1 - 50) * fb_w + 96) * 4;
      CHECK(px[top + 0] > 220 && px[top + 1] < 10 && px[top + 2] < 35);
      CHECK(px[mid + 0] >= 110 && px[mid + 0] <= 145 && px[mid + 1] < 10 && px[mid + 2] >= 110 && px[mid + 2] <= 145);
      CHECK(px[bot + 0] < 35 && px[bot + 1] < 10 && px[bot + 2] > 220);
    }
    // 2: blue->transparent fade over white at x=78 pt (156 px), y=11/18/25 pt (22/36/50 px)
    {
      int top = ((fb_h - 1 - 22) * fb_w + 156) * 4;
      int mid = ((fb_h - 1 - 36) * fb_w + 156) * 4;
      int bot = ((fb_h - 1 - 50) * fb_w + 156) * 4;
      CHECK(px[top + 2] > 240 && px[top + 0] < 35 && px[top + 1] < 35);
      CHECK(px[mid + 2] > 240 && px[mid + 0] >= 110 && px[mid + 0] <= 145 && px[mid + 1] >= 110 && px[mid + 1] <= 145);
      CHECK(px[bot + 2] > 240 && px[bot + 0] > 220 && px[bot + 1] > 220);
    }
    free(px);
    CHECK(glGetError() == GL_NO_ERROR);
    if (failed == f0) printf("gles_render: shape_kind11_linear_gradient ok\n");
  }

  SEG(plain_predicates) plain_predicates_test();

  // ScrollShift 0-diff pixel parity test:
  // Tests scrolled rounded cards inside clip (0, 0, 150, 300) at 2x scale with:
  // - fixed frosted glass top bar (0..44) and bottom bar (256..300)
  // - fixed scrollbar (x=144..148) and translucent floating button (alpha=0.72)
  // Verifies 0-diff vs fresh whole-frame render in BOTH offscreen mode and onscreen canvas_fb ping-pong mode,
  // plus lazy canvas_fb2 allocation and mb_render_trim cleanup.
  SEG(tiler_scroll_direct) {
    int f0 = failed;
    float sc[32 * MB_INST];
    int sn = 0;
    // Helper macro to build the scene at scroll offset `sy` (points)
    #define BUILD_SCROLL_SCENE(sy) do { \
      sn = 0; \
      /* Solid uniform background covering full clip */ \
      rect_at(sc + sn * MB_INST, 0, 0, 150, 300, 0, 0.94, 0.95, 0.97, 0, 150.0, 300.0); \
      sn++; \
      /* 10 scrolled rounded cards with distinct colors & rounded inner clip */ \
      for (int ci = 0; ci < 10; ci++) { \
        double cy = 10.0 + ci * 42.0 + (sy); \
        double r_c = 0.2 + 0.07 * ci; \
        double g_c = 0.35 + 0.05 * ((ci * 3) % 7); \
        double b_c = 0.85 - 0.06 * ci; \
        rect_at(sc + sn * MB_INST, 10, cy, 126, 34, 0, r_c, g_c, b_c, 0, 150.0, 300.0); \
        sc[sn * MB_INST + 4] = 8.0f; /* rounded corners */ \
        sc[sn * MB_INST + 53] = -24.0f; /* smooth fade fixed to the viewport */ \
        sn++; \
        rect_at(sc + sn * MB_INST, 18, cy + 10, 72, 12, 0, 1.0, 1.0, 1.0, 0, 150.0, 300.0); \
        sc[sn * MB_INST + 4] = 3.0f; \
        sn++; \
      } \
      /* Fixed frosted glass top bar (y=0..24, blur=3, capture id -601) */ \
      rect_at(sc + sn * MB_INST, 0, 0, 150, 24, 5, 1.0, 1.0, 1.0, -601.0, 150.0, 300.0); \
      sc[sn * MB_INST + 7] = 3.0f; \
      sc[sn * MB_INST + 11] = 0.25f; \
      sn++; \
      /* Fixed frosted glass bottom bar (y=276..300, blur=3, capture id -602) */ \
      rect_at(sc + sn * MB_INST, 0, 276, 150, 24, 5, 1.0, 1.0, 1.0, -602.0, 150.0, 300.0); \
      sc[sn * MB_INST + 7] = 3.0f; \
      sc[sn * MB_INST + 11] = 0.25f; \
      sn++; \
      /* Fixed scrollbar */ \
      rect_at(sc + sn * MB_INST, 144, 80, 4, 48, 0, 0.2, 0.2, 0.25, 0, 150.0, 300.0); \
      sc[sn * MB_INST + 4] = 2.0f; \
      sc[sn * MB_INST + 11] = 0.55f; \
      sn++; \
      /* Translucent floating overlay button */ \
      rect_at(sc + sn * MB_INST, 112, 190, 24, 24, 0, 0.12, 0.45, 0.92, 0, 150.0, 300.0); \
      sc[sn * MB_INST + 4] = 12.0f; \
      sc[sn * MB_INST + 11] = 0.72f; \
      sn++; \
    } while (0)

    // 1) Reference whole-frame render at sy = -16.0 (dy_px = -32 @ 2x)
    offscreen = 1;
    canvas_ok = 0;
    BUILD_SCROLL_SCENE(-16.0);
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(sc, sn, 0.94, 0.95, 0.97);
    unsigned char *ref_up = pixels_of_fb(test_fb);

    // 2) Reference whole-frame render at sy = -4.0 (scrolled back down by +12.0 => dy_px = +24 @ 2x)
    canvas_ok = 0;
    BUILD_SCROLL_SCENE(-4.0);
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(sc, sn, 0.94, 0.95, 0.97);
    unsigned char *ref_down = pixels_of_fb(test_fb);

    // 3) Onscreen ping-pong canvas_fb <-> canvas_fb2 path (offscreen = 0, target_fb = test_fb)
    mb_render_trim();
    offscreen = 0;
    CHECK(canvas_fb2 == 0);
    // Baseline frame at sy = 0.0 (partial dirty < 65% triggers canvas_fb creation + whole draw into canvas_fb since canvas_ok==0)
    BUILD_SCROLL_SCENE(0.0);
    mb_host_render_dirty(0, 0, 10, 10);
    gl_present(sc, sn, 0.94, 0.95, 0.97);
    CHECK(canvas_fb != 0 && canvas_ok == 1 && canvas_fb2 == 0);
    GLuint fb_before = canvas_fb;

    // Scroll up by 16pt (dy_px = -32): dirty = exposed bottom strip + top glass + bottom glass + scrollbar + overlay old/new
    BUILD_SCROLL_SCENE(-16.0);
    mb_host_render_scroll_shift(0, 0, 150, 300, 0, -32);
    mb_host_render_dirty(0, 0, 150, 40);      // top glass + blur margin + corner band
    mb_host_render_dirty(0, 260, 150, 40);    // bottom glass + blur margin + exposed bottom strip (284..300) + corner band
    mb_host_render_dirty(142, 62, 8, 68);     // scrollbar current + shifted-old
    mb_host_render_dirty(110, 172, 28, 44);   // floating button current + shifted-old
    gl_present(sc, sn, 0.94, 0.95, 0.97);
    CHECK(canvas_fb2 != 0 && canvas_fb != fb_before && canvas_ok == 1);
    unsigned char *got_up = pixels_of_fb(test_fb);
    int diff_up = 0;
    for (int i = 0; i < fb_w * fb_h * 4; i++) {
      if (got_up[i] != ref_up[i]) diff_up++;
    }
    CHECK(diff_up == 0);
    free(got_up);

    // Scroll back down by 12pt (dy_px = +24): ping-pong swaps back to fb_before!
    BUILD_SCROLL_SCENE(-4.0);
    mb_host_render_scroll_shift(0, 0, 150, 300, 0, 24);
    mb_host_render_dirty(0, 0, 150, 40);      // top glass + margin + exposed top strip (0..12) + corner band
    mb_host_render_dirty(0, 260, 150, 40);    // bottom glass + margin + corner band
    mb_host_render_dirty(142, 78, 8, 64);     // scrollbar current + shifted-old
    mb_host_render_dirty(110, 188, 28, 40);   // floating button current + shifted-old
    gl_present(sc, sn, 0.94, 0.95, 0.97);
    CHECK(canvas_fb == fb_before && canvas_ok == 1);
    unsigned char *got_down = pixels_of_fb(test_fb);
    int diff_down = 0;
    for (int i = 0; i < fb_w * fb_h * 4; i++) {
      if (got_down[i] != ref_down[i]) diff_down++;
    }
    CHECK(diff_down == 0);
    free(got_down);

    // Verify mb_render_trim frees both canvas_fb and canvas_fb2
    mb_render_trim();
    CHECK(canvas_fb == 0 && canvas_fb2 == 0 && canvas_ok == 0 && shift_has == 0);

    // 3b) Android tiler (gl_parts_whole = 1, a window): a scroll drawn whole straight onto the surface (no canvas_fb,
    // no canvas_fb2, nothing copied onto it), byte for byte the frame drawn cold; the surface's run kept (shown), so
    // the small change after the scroll stops is drawn in part at once (surface_part), never shut out by a kept canvas
    // (MB_SP_PRE_SHIFT_WARM | MB_SP_PRE_CANVAS_OK)
    {
      int saved_pw = gl_parts_whole, saved_age = test_age;
      // (the cold reference of the frame after the scroll: the floating button another color)
      offscreen = 1;
      canvas_ok = 0;
      BUILD_SCROLL_SCENE(-4.0);
      sc[(sn - 1) * MB_INST + 8] = 0.85f;
      sc[(sn - 1) * MB_INST + 9] = 0.25f;
      sc[(sn - 1) * MB_INST + 10] = 0.15f;
      mb_host_render_dirty(0, 0, -1, -1);
      gl_present(sc, sn, 0.94, 0.95, 0.97);
      unsigned char *ref_btn = pixels_of_fb(test_fb);
      // (the cold references of three scrolls in a row, -16 -> -10 -> -7 -> -4 pt)
      static const double scroll_at[] = {-10.0, -7.0, -4.0};
      unsigned char *cold_at[3];
      for (int step = 0; step < 3; step++) {
        canvas_ok = 0;
        BUILD_SCROLL_SCENE(scroll_at[step]);
        mb_host_render_dirty(0, 0, -1, -1);
        gl_present(sc, sn, 0.94, 0.95, 0.97);
        cold_at[step] = pixels_of_fb(test_fb);
      }
      offscreen = 0;
      mb_render_trim();
      gl_parts_whole = 1;
      test_age = 1;
      surface_forget();
      glass_forget();
      CHECK(!canvas_fb && !canvas_fb2 && !canvas_ok);
      // (a cold frame, still frames after it: the glass's captures settled)
      for (int q = 0; q < 4; q++) {
        BUILD_SCROLL_SCENE(-16.0);
        mb_host_render_dirty(0, 0, -1, -1);
        tiler_present(sc, sn, 0.94, 0.95, 0.97);
      }
      // (three scrolls in a row, -16 -> -10 -> -7 -> -4 pt: each drawn whole straight onto the surface, no canvas,
      // the run started anew each frame, byte for byte the frame drawn cold)
      double was_at = -16.0;
      for (int step = 0; step < 3; step++) {
        BUILD_SCROLL_SCENE(scroll_at[step]);
        int dy_px = (int)round((scroll_at[step] - was_at) * 2.0);
        was_at = scroll_at[step];
        mb_host_render_scroll_shift(0, 0, 150, 300, 0, dy_px);
        mb_host_render_dirty(0, 0, 150, 40);
        mb_host_render_dirty(0, 260, 150, 40);
        mb_host_render_dirty(142, 62, 8, 80);
        mb_host_render_dirty(110, 172, 28, 56);
        tiler_present(sc, sn, 0.94, 0.95, 0.97);
        CHECK(!canvas_fb && !canvas_fb2 && !canvas_ok && !shift_has);
        CHECK(surface_run.shown >= 1 && dmg_calls == 0 && !dmg_bad);
        unsigned char *got_pw = pixels_of_fb(test_fb);
        CHECK(memcmp(got_pw, cold_at[step], (size_t)fb_w * fb_h * 4) == 0);
        if (step == 2) CHECK(memcmp(got_pw, ref_down, (size_t)fb_w * fb_h * 4) == 0);
        free(got_pw);
        free(cold_at[step]);
      }
      // (the scroll stopped: the button alone changes, drawn in part on the surface the scroll left)
      gl_surface_part_diag_reset();
      BUILD_SCROLL_SCENE(-4.0);
      sc[(sn - 1) * MB_INST + 8] = 0.85f;
      sc[(sn - 1) * MB_INST + 9] = 0.25f;
      sc[(sn - 1) * MB_INST + 10] = 0.15f;
      mb_host_render_dirty(110, 188, 28, 28);
      tiler_present(sc, sn, 0.94, 0.95, 0.97);
      MBGlSurfacePartDiag pd;
      gl_surface_part_diag_take(&pd);
      if (pd.hits < 1)
        fprintf(stderr, "tiler_scroll_then_part: hits=%u misses=%u reason=%d sub=0x%x age=%d shown=%d\n", pd.hits,
                pd.misses, pd.last_reason, pd.last_sub, pd.last_age, pd.last_shown);
      CHECK(pd.hits == 1 && pd.misses == 0 && pd.last_reason == MB_SP_HIT && pd.last_age == 1);
      CHECK(dmg_calls == 1 && !dmg_bad && dmg_n >= 1);
      CHECK(!canvas_fb && !canvas_fb2 && !canvas_ok);
      {
        unsigned char *got_btn = pixels_of_fb(test_fb);
        CHECK(memcmp(got_btn, ref_btn, (size_t)fb_w * fb_h * 4) == 0);
        free(got_btn);
      }
      free(ref_btn);
      printf("gles_render: tiler_scroll_direct ok (hits=%u dmg=%d)\n", pd.hits, dmg_n);
      test_age = saved_age;
      surface_forget();
      gl_parts_whole = saved_pw;
      mb_render_trim();
    }

    // Six settling capsules already fit inside the two damaged bars. The last two
    // straddle the viewport, so combining them would cancel the scroll blit.
    {
      const int saved_pw = gl_parts_whole;
      const double saved_dt = ad_fixed_dt;
      unsigned char *reference = NULL;
      gl_parts_whole = 0;
      gl_set_fixed_dt(1.0 / 120.0);
      for (int partial = 0; partial <= 1; partial++) {
        mb_render_trim();
        glass_forget();
        offscreen = 0;
        for (int frame = -1; frame <= 1; frame++) {
          BUILD_SCROLL_SCENE(frame == 1 ? -4.0 : -16.0);
          // New slots start settled. Change their backdrop on the warm-up frame.
          if (frame < 0)
            rect_at(sc + sn++ * MB_INST, 0, 0, 150, 300, 0, 0, 0, 0, 0, 150, 300);
          for (int i = 0; i < 6; i++) {
            const double xs[] = {53, 53, 100, 4, 4, 100};
            float *g = sc + sn++ * MB_INST;
            rect_at(g, xs[i], i % 2 ? 279 : 5, 46, 16, 6, 0.98, 0.98, 0.98, -610 - i, 150, 300);
            g[4] = 8; g[6] = 1; g[7] = 2;
            g[11] = 0.4f; g[13] = 10; g[14] = -1; g[15] = 1;
          }
          GLuint prior = canvas_fb;
          if (frame == 0 || (frame == 1 && partial)) {
            mb_host_render_scroll_shift(0, 0, 150, 300, 0, frame ? 24 : -32);
            mb_host_render_dirty(0, 0, 150, 40);
            mb_host_render_dirty(0, 260, 150, 40);
            mb_host_render_dirty(110, 78, 40, 150); // both fixed overlays and their shifted positions
          } else {
            // Discard the warm canvas and cached captures, preserving temporal state.
            canvas_invalidate();
            slots_invalidate();
            mb_host_render_dirty(0, 0, -1, -1);
          }
          gl_present(sc, sn, 0.94, 0.95, 0.97);
          if (frame < 0) continue;
          if (frame == 0) {
            int settling = 0;
            for (int i = 0; i < MB_ADAPTIVE_MAX; i++)
              if (ad_slots[i].active && ad_slots[i].settle_left > 0) settling++;
            CHECK(gl_adaptive_settling() && settling == 6);
            CHECK(canvas_ok && canvas_fb && !canvas_fb2);
          } else if (partial) {
            CHECK(canvas_ok && canvas_fb && canvas_fb != prior && canvas_fb2 == prior);
            unsigned char *pixels = pixels_of_fb(test_fb);
            CHECK(memcmp(reference, pixels, (size_t)fb_w * fb_h * 4) == 0);
            free(pixels);
          } else {
            reference = pixels_of_fb(test_fb);
          }
        }
      }
      free(reference);
      gl_set_fixed_dt(saved_dt);
      gl_parts_whole = saved_pw;
      mb_render_trim();
    }

    // 4) Offscreen ScrollShift path (offscreen = 1)
    offscreen = 1;
    canvas_ok = 0;
    BUILD_SCROLL_SCENE(0.0);
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(sc, sn, 0.94, 0.95, 0.97);
    BUILD_SCROLL_SCENE(-16.0);
    mb_host_render_scroll_shift(0, 0, 150, 300, 0, -32);
    mb_host_render_dirty(0, 0, 150, 40);
    mb_host_render_dirty(0, 260, 150, 40);
    mb_host_render_dirty(142, 62, 8, 68);
    mb_host_render_dirty(110, 172, 28, 44);
    gl_present(sc, sn, 0.94, 0.95, 0.97);
    unsigned char *got_off = pixels_of_fb(test_fb);
    int diff_off = 0;
    for (int i = 0; i < fb_w * fb_h * 4; i++) {
      if (got_off[i] != ref_up[i]) diff_off++;
    }
    CHECK(diff_off == 0);
    free(got_off);

    #undef BUILD_SCROLL_SCENE
    free(ref_up);
    free(ref_down);
    mb_render_trim();
    CHECK(glGetError() == GL_NO_ERROR);
    if (failed == f0) printf("gles_render: scroll_shift_0diff ok\n");
  }

  // ScrollShift regression tests for stretched viewport fallback & continuous rounded clip (s = 0 / 0.5 / 1.0):
  // Verifies 0/180,000 pixel diff in both offscreen=0 and offscreen=1 modes.
  SEG(scroll_shift_review) {
    int f0 = failed;
    size_t pixels = (size_t)fb_w * (size_t)fb_h;
    // (a) Stretched viewport (cur_h=330, scale=2.0, fb_h=600) must fall back to whole-frame redraw with 0-diff
    for (int mode = 0; mode < 2; mode++) {
      offscreen = mode;
      canvas_ok = 0;
      gl_parts_whole = 0;
      double saved_h = cur_h;
      cur_h = 330.0;
      float sc[2 * MB_INST], *row = sc + MB_INST;
      rect_at(sc, 0, 0, 150, cur_h, 0, 0.25, 0.25, 0.25, 0, 150, cur_h);
      rect_at(row, 35, 100.25, 65, 32, 0, 1.0, 1.0, 1.0, 0, 150, cur_h);
      row[4] = 2.0f;
      double mask = 0.0;
      mb_host_group_set(9911, row, &mask, 1);
      memset(row, 0, MB_INST * sizeof(float));
      row[5] = 13.0f; row[12] = 9911.0f; row[14] = 1.0f;
      row[16] = 0.0f; row[17] = 0.0f; row[18] = 150.0f; row[19] = (float)cur_h;
      unsigned char *ref = NULL;
      for (int pass = 0; pass < 3; pass++) {
        row[1] = pass == 1 ? 0.0f : 12.0f;
        if (pass == 0) mb_host_render_dirty(0, 0, -1, -1);
        else if (pass == 1) mb_host_render_dirty(0, 0, mode ? -1 : 2, mode ? -1 : 2);
        else {
          mb_host_render_scroll_shift(0, 0, 150, cur_h, 0, 24);
          mb_host_render_dirty(0, 0, 150, 12.0);
        }
        gl_present(sc, 2, 0.0, 0.0, 0.0);
        if (pass == 0) ref = pixels_of_fb(test_fb);
        if (pass == 2) {
          unsigned char *got = pixels_of_fb(test_fb);
          int diff = 0;
          for (size_t i = 0; i < pixels; i++)
            if (memcmp(ref + 4 * i, got + 4 * i, 4)) diff++;
          CHECK(diff == 0);
          free(ref);
          free(got);
        }
      }
      cur_h = saved_h;
      mb_render_trim();
    }

    // (b) Continuous rounded clip corners (r=55, smoothing=0.0 / 0.5 / 1.0) with corner_sl.h band multiplier => 0-diff
    for (int mode = 0; mode < 2; mode++) {
      for (int s_idx = 0; s_idx < 3; s_idx++) {
        double smooth = s_idx * 0.5;
        double mult = smooth < 0.0 ? 1.0 : (smooth >= 1.0 ? 1.25 : 1.75);
        double band = 55.0 * mult + 1.5;
        offscreen = mode;
        canvas_ok = 0;
        gl_parts_whole = 0;
        cur_h = 300.0;
        float sc[2 * MB_INST], *row = sc + MB_INST;
        rect_at(sc, 0, 0, 150, cur_h, 0, 0.25, 0.25, 0.25, 0, 150, cur_h);
        if (s_idx == 2) sc[8] = sc[9] = sc[10] = 0.0f;
        rect_at(row, 0, -80.0, 150, 500, 0, 1.0, 1.0, 1.0, 0, 150, cur_h);
        for (int j = 0; j < 4; j++) {
          row[24 + j] = 55.0f;
          row[28 + j] = (float)smooth;
        }
        round_clip_of(row);
        double mask = 0.0;
        mb_host_group_set(9912, row, &mask, 1);
        memset(row, 0, MB_INST * sizeof(float));
        row[5] = 13.0f; row[12] = 9912.0f; row[14] = 1.0f;
        row[16] = 0.0f; row[17] = 0.0f; row[18] = 150.0f; row[19] = (float)cur_h;
        unsigned char *ref = NULL;
        for (int pass = 0; pass < 3; pass++) {
          row[1] = pass == 1 ? 0.0f : 12.0f;
          if (pass == 0) mb_host_render_dirty(0, 0, -1, -1);
          else if (pass == 1) mb_host_render_dirty(0, 0, mode ? -1 : 2, mode ? -1 : 2);
          else {
            mb_host_render_scroll_shift(0, 0, 150, cur_h, 0, 24);
            mb_host_render_dirty(0, 0, 150, 12.0 + band);
            mb_host_render_dirty(0, cur_h - band, 150, band);
          }
          gl_present(sc, 2, 0.0, 0.0, 0.0);
          if (pass == 0) ref = pixels_of_fb(test_fb);
          if (pass == 2) {
            unsigned char *got = pixels_of_fb(test_fb);
            int diff = 0;
            for (size_t i = 0; i < pixels; i++)
              if (memcmp(ref + 4 * i, got + 4 * i, 4)) diff++;
            CHECK(diff == 0);
            free(ref);
            free(got);
          }
        }
        mb_render_trim();
      }
    }
    // (c) Moving hard clip edge without Float32 drift (row[17]=120.25f, moves=2, dy=12, scale=2) => 0/180,000 diff
    for (int mode = 0; mode < 2; mode++) {
      offscreen = mode;
      canvas_ok = 0;
      gl_parts_whole = 0;
      cur_h = 300.0;
      float sc[2 * MB_INST], *row = sc + MB_INST;
      rect_at(sc, 0, 0, 150, cur_h, 0, 0.25, 0.25, 0.25, 0, 150, cur_h);
      rect_at(row, 35, 80.0, 65, 80, 0, 1.0, 1.0, 1.0, 0, 150, cur_h);
      row[4] = 2.0f;
      row[17] = 120.25f;
      double mask = 2.0;
      mb_host_group_set(9913, row, &mask, 1);
      memset(row, 0, MB_INST * sizeof(float));
      row[5] = 13.0f; row[12] = 9913.0f; row[14] = 1.0f;
      row[16] = 0.0f; row[17] = 0.0f; row[18] = 150.0f; row[19] = (float)cur_h;
      unsigned char *ref = NULL;
      for (int pass = 0; pass < 3; pass++) {
        row[1] = pass == 1 ? 0.0f : 12.0f;
        if (pass == 0) mb_host_render_dirty(0, 0, -1, -1);
        else if (pass == 1) mb_host_render_dirty(0, 0, mode ? -1 : 2, mode ? -1 : 2);
        else {
          mb_host_render_scroll_shift(0, 0, 150, cur_h, 0, 24);
          mb_host_render_dirty(0, 0, 150, 12.0);
        }
        gl_present(sc, 2, 0.0, 0.0, 0.0);
        if (pass == 0) ref = pixels_of_fb(test_fb);
        if (pass == 2) {
          unsigned char *got = pixels_of_fb(test_fb);
          int diff = 0;
          for (size_t i = 0; i < pixels; i++)
            if (memcmp(ref + 4 * i, got + 4 * i, 4)) diff++;
          CHECK(diff == 0);
          free(ref);
          free(got);
        }
      }
      mb_render_trim();
    }
    offscreen = 1;
    CHECK(glGetError() == GL_NO_ERROR);
    if (failed == f0) printf("gles_render: scroll_shift_review_regressions ok\n");
  }

  SEG(glass_topdown_height) glass_topdown_height_invariant_test();
  SEG(shift_trim) shift_trim_test();
  cur_h = 1.0e30;
  cur_scale = 3;
  CHECK(gl_view_height() == fb_h && shift_stretched());
  SEG(fractional_floor) fractional_floor_test();
  SEG(panel_floor_fold) panel_floor_fold_test();
  SEG(scroll_density_1_0) scroll_density_test(1, 0);
  SEG(scroll_density_2_0) scroll_density_test(2, 0);
  SEG(scroll_density_3_0) scroll_density_test(3, 0);
  SEG(scroll_density_3_6_0) scroll_density_test(3.6, 0);
  SEG(scroll_density_2_1) scroll_density_test(2, 1);
  SEG(scroll_density_3_1) scroll_density_test(3, 1);
  SEG(scroll_density_3_6_1) scroll_density_test(3.6, 1);
  SEG(vertex_attrib_budget) vertex_attrib_budget_test(test_fb);
  SEG(flat_either_vertex) flat_either_vertex_test();
  SEG(inst_ring) inst_ring_test(test_fb);
  SEG(blur_layer_clear_partial) {
    int f0 = failed;
    fb_w = 300;
    fb_h = 600;
    vhp = fb_h;
    vy0 = 0;
    cur_w = 150.0;
    cur_h = 300.0;
    cur_scale = 2.0;
    offscreen = 1;
    target_fb = test_fb;
    glBindFramebuffer(GL_FRAMEBUFFER, test_fb);
    current_draw_fb = test_fb;
    size_t pixels = (size_t)fb_w * (size_t)fb_h;

    float small_sc[5 * MB_INST];
    int sn = 0;
    rect_at(small_sc + sn++ * MB_INST, 0, 0, 150, 300, 0, 0.15, 0.15, 0.18, 0, 150.0, 300.0);
    rect_at(small_sc + sn * MB_INST, 50, 50, 50, 50, 14, 0, 0, 0, 0, 150.0, 300.0);
    small_sc[sn++ * MB_INST + 7] = 1.0f;
    rect_at(small_sc + sn++ * MB_INST, 50, 50, 50, 50, 0, 0.10, 0.10, 0.12, 0, 150.0, 300.0);
    // Frosted glass with sigma=16 inside the small blur layer: its blur kernel reads well past (45..105),
    // so stale red pixels left in bl_lv[0] outside the scissored clear bleed into the glass.
    rect_at(small_sc + sn * MB_INST, 50, 50, 50, 50, 5, 1.0, 1.0, 1.0, -1, 150.0, 300.0);
    small_sc[sn * MB_INST + 4] = 8.0f;
    small_sc[sn * MB_INST + 6] = 1.0f;
    small_sc[sn * MB_INST + 7] = 16.0f;
    small_sc[sn * MB_INST + 11] = 0.05f;
    small_sc[sn * MB_INST + 15] = 1.0f;
    sn++;
    rect_at(small_sc + sn++ * MB_INST, 50, 50, 50, 50, 15, 0, 0, 0, 0, 150.0, 300.0);

    float big_sc[4 * MB_INST];
    int bn = 0;
    rect_at(big_sc + bn++ * MB_INST, 0, 0, 150, 300, 0, 0.15, 0.15, 0.18, 0, 150.0, 300.0);
    rect_at(big_sc + bn * MB_INST, 10, 10, 130, 130, 14, 0, 0, 0, 0, 150.0, 300.0);
    big_sc[bn++ * MB_INST + 7] = 1.0f;
    rect_at(big_sc + bn++ * MB_INST, 10, 10, 130, 130, 0, 1.0, 0.0, 0.0, 0, 150.0, 300.0);
    rect_at(big_sc + bn++ * MB_INST, 10, 10, 130, 130, 15, 0, 0, 0, 0, 150.0, 300.0);

    // Cold reference with a freshly allocated blur-layer target (transparent outside the small layer).
    // Warm up the blur-layer scratch pyramid to big_sc's size first with an empty transparent layer so ref and got
    // share identical scratch dimensions and differ only when stale red pixels survive outside glScissor.
    glass_free();
    canvas_lost();
    gl_adaptive_reset();
    {
      float warm_sc[3 * MB_INST];
      int wn = 0;
      rect_at(warm_sc + wn++ * MB_INST, 0, 0, 150, 300, 0, 0.15, 0.15, 0.18, 0, 150.0, 300.0);
      rect_at(warm_sc + wn * MB_INST, 10, 10, 130, 130, 14, 0, 0, 0, 0, 150.0, 300.0);
      warm_sc[wn++ * MB_INST + 7] = 1.0f;
      rect_at(warm_sc + wn++ * MB_INST, 10, 10, 130, 130, 15, 0, 0, 0, 0, 150.0, 300.0);
      mb_host_render_dirty(0, 0, -1, -1);
      gl_present(warm_sc, wn, 0.0, 0.0, 0.0);
    }
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(small_sc, sn, 0.0, 0.0, 0.0);
    unsigned char *ref = pixels_of_fb(test_fb);

    // Draw a larger red blur layer to populate bl_lv[0] outside (50, 50, 50, 50), then redraw small_sc in parts.
    // Forget cached glass slots before got so the glass inside small_sc actually recaptures from bl_lv[0].
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(big_sc, bn, 0.0, 0.0, 0.0);
    glass_forget();
    mb_host_render_dirty(0, 0, 150, 155);
    gl_present(small_sc, sn, 0.0, 0.0, 0.0);
    unsigned char *got = pixels_of_fb(test_fb);

    int diff = 0, max_d = 0;
    for (size_t i = 0; i < pixels; i++) {
      int d = 0;
      for (int c = 0; c < 4; c++) {
        int cd = abs((int)ref[4 * i + c] - (int)got[4 * i + c]);
        if (cd > d) d = cd;
      }
      if (d > 0) {
        diff++;
        if (d > max_d) max_d = d;
      }
    }
    if (diff > 0)
      printf("gles_render: blur_layer_clear_partial diff=%d max_delta=%d\n", diff, max_d);
    CHECK(diff == 0);
    free(ref);
    free(got);
    CHECK(glGetError() == GL_NO_ERROR);
    if (failed == f0) printf("gles_render: blur_layer_clear_partial ok\n");
  }
  SEG(lens_cull_own_box) {
    int f0 = failed;
    fb_w = 300;
    fb_h = 600;
    vhp = fb_h;
    vy0 = 0;
    cur_w = 150.0;
    cur_h = 300.0;
    cur_scale = 2.0;
    offscreen = 1;
    target_fb = test_fb;
    glBindFramebuffer(GL_FRAMEBUFFER, test_fb);
    current_draw_fb = test_fb;
    size_t pixels = (size_t)fb_w * (size_t)fb_h;

    float sc[3 * MB_INST];
    int n = 0;
    rect_at(sc + n++ * MB_INST, 0, 0, 150, 300, 0, 0.10, 0.25, 0.75, 0, 150.0, 300.0);
    float *ln = sc + n++ * MB_INST;
    rect_at(ln, 40, 40, 50, 50, 8, 1.0, 0.95, 0.90, 0, 150.0, 300.0);
    ln[4] = 8.0f;
    ln[7] = 0.0f;
    ln[11] = 1.0f;
    ln[12] = 1.0f;
    ln[13] = 24.0f;
    ln[14] = 24.0f;
    ln[15] = 1.0f;
    // Child stops at x=70 (cx1=71, bpad=2 -> bx1_lim=73 -> lx1=148 <= rx0=150), while the lens's own box extends to
    // x=90 and its bevel refraction pulls child pixels from x~68 into the partial dirty rect (75, 40, 15, 50).
    rect_at(sc + n++ * MB_INST, 42, 46, 28, 38, 0, 1.0, 0.90, 0.10, 0, 150.0, 300.0);

    canvas_lost();
    glass_forget();
    gl_adaptive_reset();
    mb_host_render_dirty(0, 0, -1, -1);
    gl_present(sc, n, 0.0, 0.0, 0.0);
    unsigned char *ref = pixels_of_fb(test_fb);

    // Partial redraw covering only the right edge of the lens (outside the child's padded bbox).
    mb_host_render_dirty(75, 40, 15, 50);
    gl_present(sc, n, 0.0, 0.0, 0.0);
    unsigned char *got = pixels_of_fb(test_fb);

    int diff = 0, max_d = 0;
    for (size_t i = 0; i < pixels; i++) {
      int d = 0;
      for (int c = 0; c < 4; c++) {
        int cd = abs((int)ref[4 * i + c] - (int)got[4 * i + c]);
        if (cd > d) d = cd;
      }
      if (d > 0) {
        diff++;
        if (d > max_d) max_d = d;
      }
    }
    if (diff > 0)
      printf("gles_render: lens_cull_own_box diff=%d max_delta=%d\n", diff, max_d);
    CHECK(diff == 0);
    free(ref);
    free(got);
    CHECK(glGetError() == GL_NO_ERROR);
    if (failed == f0) printf("gles_render: lens_cull_own_box ok\n");
  }
  glass_free();
  glDeleteFramebuffers(1, &test_fb);
  glDeleteTextures(1, &test_tex);
  if (test_under_white_tex) glDeleteTextures(1, &test_under_white_tex);
  if (test_pic_tex) glDeleteTextures(1, &test_pic_tex);
  if (test_white_pic_tex) glDeleteTextures(1, &test_white_pic_tex);
  eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  eglDestroyContext(dpy, ctx);
  sim_discarded_n = 0;
  SEG(program_recovery) program_recovery(dpy, ncfg > 0 ? cfg : EGL_NO_CONFIG_KHR, ctx_attrs);
  eglTerminate(dpy);

  // (in every frame above: the adaptive capsules' and the bare words' states and peaks never discarded,
  // sim_sticky_discard)
  CHECK(kept_state_discards == 0);
  // (and, sim_sticky_discard on throughout: no scissored draw ever began on tiles a discard left unloaded, and every
  // discard was simulated)
  if (sticky_discard_scissored_draws || sim_discarded_overflows)
    printf("gles_render_test: sticky_discard_scissored_draws=%d sim_discarded_overflows=%d\n",
           sticky_discard_scissored_draws, sim_discarded_overflows);
  CHECK(sticky_discard_scissored_draws == 0);
  CHECK(sim_discarded_overflows == 0);
  SEG(frame_mail_quiet) frame_mail_quiet_test();
  SEG(progs_ahead_gate) progs_ahead_gate_test();
  // (every segment reached in order, and this part's all run)
  {
    int mine = 0;
    for (int s = 0; s < SEG_COUNT; s++) mine += !part_k || seg_part[s] == part_k;
    CHECK(seg_next == SEG_COUNT && seg_ran == mine);
  }
  if (!failed) {
    if (part_k) printf("gles_render_test: part %d/%d OK\n", part_k, part_n);
    else printf("gles_render_test: OK\n");
  }
  return failed;
}
