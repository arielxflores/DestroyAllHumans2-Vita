/*
 * nv2a_glq.h - the GPU thread's GL calls, handed to a second thread.
 *
 * On the Vita the pushbuffer executor's thread did two jobs one after the
 * other for every draw: working out what the NV2A was asked for (decoding
 * the pushbuffer, vertex and texture caches, alpha-test analysis) and then
 * telling vitaGL (state, uniforms, the draw call, which itself does a few
 * microseconds of shader patching and buffer work). The second half is a
 * quarter of the thread's time, and it only needs values -- so it moves to
 * its own thread on core 0, and the two halves overlap.
 *
 * Included by nv2a_gpu_gl.inc after vitaGL.h. The GL entry points the
 * renderer calls during a frame become macros that append a record to a
 * single-producer ring (copying anything a pointer argument points at: index
 * lists, uniform arrays, client vertex arrays). Everything else -- creating
 * and deleting objects, texture uploads, shader compiles, anything with a
 * result -- first waits until the GL thread has caught up (glq_sync) and
 * then calls vitaGL directly from the executor's thread, so vitaGL is still
 * only ever entered by one thread at a time. RECOMP_GLQ=0 turns it off.
 */
#ifndef NV2A_GLQ_H
#define NV2A_GLQ_H

#if defined(__vita__) || defined(GLQ_TEST) || defined(GLQ_DESKTOP)

void glq_start(void);          /* after vitaGL is up, on the executor's thread */
void glq_sync(void);           /* wait until every queued call has been made */
int  glq_running(void);
void glq_report(double secs, uint32_t frames);   /* [FPS] line */

/* the renderer's direct pokes into vitaGL, as queue records */
extern GLuint glq_pend_vbo;                 /* *(void **)vbo = ptr, made before the next GL call */
extern const void *glq_pend_ptr;
#define glq_vbo_storage(vbo, ptr) ((void)(glq_pend_ptr = (ptr), glq_pend_vbo = (vbo)))
void glq_buf_storage(GLuint buf, const void *ptr);    /* build 115: the same poke, queued now (a second buffer in one draw) */
void glq_vbo_begin(GLenum target, GLsizeiptr bytes);  /* BufferData(NULL) ... */
void *glq_vbo_dst(void);                              /* ... map: where to copy the vertices ... */
void glq_vbo_commit(GLenum target);                   /* ... unmap */
GLint glq_present_loc(GLuint prog);                   /* the present's u_tex location */
uint64_t glq_game_cpu_us(double secs, uint32_t frames);   /* [FPS] report, then host_game_thread_cpu_us() */

/* Frame generation (build 104, RECOMP_FG; nv2a_glq_fg.inc): the GL thread keeps each frame's
 * records and, at its swap, draws them a second time with every program's uniforms
 * interpolated between the frame before and this one, then shows the two frames a refresh
 * each -- 60 frames a second out of the game's 30. */
void glq_fg_present(GLuint prog, GLint tex_loc, int w, int h);   /* the present follows (before its BindFramebuffer(0)) */
void glq_fg_fbo_class(GLuint fbo, int screen);   /* a render target's FBO: screen-sized (1) or small (0) */
int  glq_fg_mode(void);         /* RECOMP_FG: 0 off, 1 interpolate, 2 extrapolate, 3 duplicate (cost probe) */
int  glq_fg_engaged(void);      /* the frames now going out are doubled */
void glq_fg_engage(int on);     /* (dynamic resolution's governor, nv2a_gpu_gl.inc rs_tick) */
void glq_fg_user(int on);       /* the player's setting (dah2_settings.c, build 105) */
uint64_t glq_swap_wait_total_us(void);   /* the executor's waits at swaps, ever (build 106) */
int  glq_fg_hold_pop(void);     /* display callback: refreshes the next shown frame wants (0 = the title's interval) */
void glq_set_swap_hook(void (*fn)(void));   /* desktop: what a swap is */
/* build 126: visibility tests as occlusion queries (nv2a_vis.inc) */
void glq_vis_begin(uint32_t key);           /* the test with this report offset: counting starts */
void glq_vis_end(float scale);              /* ... and stops; scale = target pixels per title pixel */
int  glq_vis_result(uint32_t key, uint32_t *px);   /* the latest result for that offset (1 if any) */
void glq_vis_stats(uint32_t out[3]);        /* [FPS]: tests made, results read, none free */
#if defined(GLQ_DESKTOP)
void glq_BlendColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a);
#endif

void glq_ActiveTexture(GLenum t);
void glq_BindTexture(GLenum t, GLuint id);
void glq_TexParameteri(GLenum t, GLenum p, GLint v);
void glq_Enable(GLenum c);
void glq_Disable(GLenum c);
void glq_BlendFunc(GLenum s, GLenum d);
void glq_BlendEquation(GLenum e);
void glq_DepthFunc(GLenum f);
void glq_PolygonOffset(GLfloat factor, GLfloat units);   /* (build 110: shadow volumes) */
void glq_DepthMask(GLboolean m);
void glq_ColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a);
void glq_StencilFunc(GLenum f, GLint ref, GLuint mask);
void glq_StencilOp(GLenum a, GLenum b, GLenum c);
void glq_StencilMask(GLuint m);
void glq_CullFace(GLenum m);
void glq_FrontFace(GLenum m);
void glq_Viewport(GLint x, GLint y, GLsizei w, GLsizei h);
void glq_Scissor(GLint x, GLint y, GLsizei w, GLsizei h);
void glq_BindFramebuffer(GLenum t, GLuint f);
void glq_BindVertexArray(GLuint a);
void glq_BindBuffer(GLenum t, GLuint b);
void glq_BufferData(GLenum t, GLsizeiptr size, const void *data, GLenum usage);
void glq_VertexAttribPointer(GLuint i, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void *ptr);
void glq_EnableVertexAttribArray(GLuint i);
void glq_DisableVertexAttribArray(GLuint i);
void glq_VertexAttrib4fv(GLuint i, const GLfloat *v);
void glq_VertexAttrib4f(GLuint i, GLfloat x, GLfloat y, GLfloat z, GLfloat w);
void glq_Uniform4fv(GLint loc, GLsizei n, const GLfloat *v);
void glq_Uniform1i(GLint loc, GLint v);
void glq_Uniform1f(GLint loc, GLfloat v);
void glq_UseProgram(GLuint p);
void glq_DrawRangeElements(GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, const void *idx);
void glq_DrawArrays(GLenum mode, GLint first, GLsizei count);
void glq_Clear(GLbitfield m);
void glq_ClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a);
void glq_ClearDepthf(GLfloat d);
void glq_ClearStencil(GLint s);
void glq_SwapBuffers(GLboolean f);

/* synchronous calls: wait for the GL thread, then call vitaGL */
void glqs_GenTextures(GLsizei n, GLuint *textures);
void glqs_DeleteTextures(GLsizei n, const GLuint *textures);
void glqs_TexImage2D(GLenum target, GLint level, GLint internalFormat, GLsizei width, GLsizei height, GLint border, GLenum format, GLenum type, const GLvoid *data);
void glqs_CompressedTexImage2D(GLenum target, GLint level, GLenum internalformat, GLsizei width, GLsizei height, GLint border, GLsizei imageSize, const void *data);
void glqs_GenBuffers(GLsizei n, GLuint *buffers);
void glqs_DeleteBuffers(GLsizei n, const GLuint *gl_buffers);
void * glqs_MapBuffer(GLenum target, GLbitfield access);
GLboolean glqs_UnmapBuffer(GLenum target);
void glqs_GenVertexArrays(GLsizei n, GLuint *res);
void glqs_DeleteVertexArrays(GLsizei n, const GLuint *gl_arrays);
void glqs_GenFramebuffers(GLsizei n, GLuint *framebuffers);
void glqs_DeleteFramebuffers(GLsizei n, const GLuint *framebuffers);
void glqs_FramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level);
void glqs_FramebufferRenderbuffer(GLenum target, GLenum attachment, GLenum renderbuffertarget, GLuint renderbuffer);
void glqs_GenRenderbuffers(GLsizei n, GLuint *renderbuffers);
void glqs_BindRenderbuffer(GLenum target, GLuint renderbuffer);
void glqs_RenderbufferStorage(GLenum target, GLenum internalformat, GLsizei width, GLsizei height);
void glqs_DeleteRenderbuffers(GLsizei n, const GLuint *renderbuffers);
GLuint glqs_CreateShader(GLenum shaderType);
void glqs_ShaderSource(GLuint handle, GLsizei count, const GLchar *const *string, const GLint *length);
void glqs_CompileShader(GLuint shader);
void glqs_ShaderBinary(GLsizei count, const GLuint *handles, GLenum binaryFormat, const void *binary, GLsizei length);
void glqs_GetShaderiv(GLuint handle, GLenum pname, GLint *params);
void glqs_GetShaderInfoLog(GLuint handle, GLsizei maxLength, GLsizei *length, GLchar *infoLog);
void glqs_DeleteShader(GLuint shad);
GLuint glqs_CreateProgram(void);
void glqs_AttachShader(GLuint prog, GLuint shad);
void glqs_BindAttribLocation(GLuint program, GLuint index, const GLchar *name);
void glqs_LinkProgram(GLuint progr);
void glqs_GetProgramiv(GLuint program, GLenum pname, GLint *params);
void glqs_GetProgramInfoLog(GLuint program, GLsizei maxLength, GLsizei *length, GLchar *infoLog);
GLint glqs_GetUniformLocation(GLuint prog, const GLchar *name);
const GLubyte * glqs_GetString(GLenum name);
void glqs_ReadPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, GLvoid *data);
void glqs_Finish(void);
#if !defined(GLQ_DESKTOP)
void * glqs_vglAlloc(uint32_t size, vglMemType type);
#endif

#if !defined(GLQ_IMPL)
#define glActiveTexture(...)            glq_ActiveTexture(__VA_ARGS__)
#define glBindTexture(...)              glq_BindTexture(__VA_ARGS__)
#define glTexParameteri(...)            glq_TexParameteri(__VA_ARGS__)
#define glEnable(...)                   glq_Enable(__VA_ARGS__)
#define glDisable(...)                  glq_Disable(__VA_ARGS__)
#define glBlendFunc(...)                glq_BlendFunc(__VA_ARGS__)
#define glBlendEquation(...)            glq_BlendEquation(__VA_ARGS__)
#define glDepthFunc(...)                glq_DepthFunc(__VA_ARGS__)
#define glPolygonOffset(...)            glq_PolygonOffset(__VA_ARGS__)
#define glDepthMask(...)                glq_DepthMask(__VA_ARGS__)
#define glColorMask(...)                glq_ColorMask(__VA_ARGS__)
#define glStencilFunc(...)              glq_StencilFunc(__VA_ARGS__)
#define glStencilOp(...)                glq_StencilOp(__VA_ARGS__)
#define glStencilMask(...)              glq_StencilMask(__VA_ARGS__)
#define glCullFace(...)                 glq_CullFace(__VA_ARGS__)
#define glFrontFace(...)                glq_FrontFace(__VA_ARGS__)
#define glViewport(...)                 glq_Viewport(__VA_ARGS__)
#define glScissor(...)                  glq_Scissor(__VA_ARGS__)
#define glBindFramebuffer(...)          glq_BindFramebuffer(__VA_ARGS__)
#define glBindVertexArray(...)          glq_BindVertexArray(__VA_ARGS__)
#define glBindBuffer(...)               glq_BindBuffer(__VA_ARGS__)
#define glBufferData(...)               glq_BufferData(__VA_ARGS__)
#define glVertexAttribPointer(...)      glq_VertexAttribPointer(__VA_ARGS__)
#define glEnableVertexAttribArray(...)  glq_EnableVertexAttribArray(__VA_ARGS__)
#define glDisableVertexAttribArray(...) glq_DisableVertexAttribArray(__VA_ARGS__)
#define glVertexAttrib4fv(...)          glq_VertexAttrib4fv(__VA_ARGS__)
#define glVertexAttrib4f(...)           glq_VertexAttrib4f(__VA_ARGS__)
#define glUniform4fv(...)               glq_Uniform4fv(__VA_ARGS__)
#define glUniform1i(...)                glq_Uniform1i(__VA_ARGS__)
#define glUniform1f(...)                glq_Uniform1f(__VA_ARGS__)
#define glUseProgram(...)               glq_UseProgram(__VA_ARGS__)
#define glDrawRangeElements(...)        glq_DrawRangeElements(__VA_ARGS__)
#define glDrawArrays(...)               glq_DrawArrays(__VA_ARGS__)
#define glClear(...)                    glq_Clear(__VA_ARGS__)
#define glClearColor(...)               glq_ClearColor(__VA_ARGS__)
#define glClearDepthf(...)              glq_ClearDepthf(__VA_ARGS__)
#define glClearStencil(...)             glq_ClearStencil(__VA_ARGS__)
#define vglSwapBuffers(...)             glq_SwapBuffers(__VA_ARGS__)
#if defined(GLQ_DESKTOP)
#define glBlendColor(...)               glq_BlendColor(__VA_ARGS__)
#endif

/* everything else waits for the GL thread, then goes straight to vitaGL:
 * one wrapper call per call site (as before the queue, so the PGO profile of
 * the renderer still matches; a "glq_sync(), call" pair would not) */
#define glGenTextures(...) glqs_GenTextures(__VA_ARGS__)
#define glDeleteTextures(...) glqs_DeleteTextures(__VA_ARGS__)
#define glTexImage2D(...) glqs_TexImage2D(__VA_ARGS__)
#define glCompressedTexImage2D(...) glqs_CompressedTexImage2D(__VA_ARGS__)
#define glGenBuffers(...) glqs_GenBuffers(__VA_ARGS__)
#define glDeleteBuffers(...) glqs_DeleteBuffers(__VA_ARGS__)
#define glMapBuffer(...) glqs_MapBuffer(__VA_ARGS__)
#define glUnmapBuffer(...) glqs_UnmapBuffer(__VA_ARGS__)
#define glGenVertexArrays(...) glqs_GenVertexArrays(__VA_ARGS__)
#define glDeleteVertexArrays(...) glqs_DeleteVertexArrays(__VA_ARGS__)
#define glGenFramebuffers(...) glqs_GenFramebuffers(__VA_ARGS__)
#define glDeleteFramebuffers(...) glqs_DeleteFramebuffers(__VA_ARGS__)
#define glFramebufferTexture2D(...) glqs_FramebufferTexture2D(__VA_ARGS__)
#define glFramebufferRenderbuffer(...) glqs_FramebufferRenderbuffer(__VA_ARGS__)
#define glGenRenderbuffers(...) glqs_GenRenderbuffers(__VA_ARGS__)
#define glBindRenderbuffer(...) glqs_BindRenderbuffer(__VA_ARGS__)
#define glRenderbufferStorage(...) glqs_RenderbufferStorage(__VA_ARGS__)
#define glDeleteRenderbuffers(...) glqs_DeleteRenderbuffers(__VA_ARGS__)
#define glCreateShader(...) glqs_CreateShader(__VA_ARGS__)
#define glShaderSource(...) glqs_ShaderSource(__VA_ARGS__)
#define glCompileShader(...) glqs_CompileShader(__VA_ARGS__)
#define glShaderBinary(...) glqs_ShaderBinary(__VA_ARGS__)
#define glGetShaderiv(...) glqs_GetShaderiv(__VA_ARGS__)
#define glGetShaderInfoLog(...) glqs_GetShaderInfoLog(__VA_ARGS__)
#define glDeleteShader(...) glqs_DeleteShader(__VA_ARGS__)
#define glCreateProgram(...) glqs_CreateProgram(__VA_ARGS__)
#define glAttachShader(...) glqs_AttachShader(__VA_ARGS__)
#define glBindAttribLocation(...) glqs_BindAttribLocation(__VA_ARGS__)
#define glLinkProgram(...) glqs_LinkProgram(__VA_ARGS__)
#define glGetProgramiv(...) glqs_GetProgramiv(__VA_ARGS__)
#define glGetProgramInfoLog(...) glqs_GetProgramInfoLog(__VA_ARGS__)
#define glGetUniformLocation(...) glqs_GetUniformLocation(__VA_ARGS__)
#define glGetString(...) glqs_GetString(__VA_ARGS__)
#define glReadPixels(...) glqs_ReadPixels(__VA_ARGS__)
#define glFinish(...) glqs_Finish(__VA_ARGS__)
#if !defined(GLQ_DESKTOP)
#define vglAlloc(...) glqs_vglAlloc(__VA_ARGS__)
#endif
#endif /* !GLQ_IMPL */

#else   /* desktop: direct calls */
#define glq_start() ((void)0)
#define glq_sync() ((void)0)
#define glq_running() 0
#define glq_report(s, f) ((void)0)
#define glq_present_loc(p) glGetUniformLocation((p), "u_tex")
#define glq_game_cpu_us(s, f) host_game_thread_cpu_us()
#define glq_fg_present(p, l, w, h) ((void)0)
#define glq_fg_fbo_class(f, s) ((void)0)
#define glq_fg_mode() 0
#define glq_fg_engaged() 0
#define glq_fg_engage(on) ((void)0)
#define glq_fg_user(on) ((void)0)
#define glq_swap_wait_total_us() ((uint64_t)0)
void glq_vis_begin(uint32_t key);           /* (nv2a_gpu_gl.inc: direct GL) */
void glq_vis_end(float scale);
int  glq_vis_result(uint32_t key, uint32_t *px);
void glq_vis_stats(uint32_t out[3]);
#endif

#endif /* NV2A_GLQ_H */
