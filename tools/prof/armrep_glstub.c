/* make armrep (build 206): EGL / GLES as nothing, for the ARM Linux build run under qemu-arm (IW_GPU_NULL=1: the GPU back
   end's CPU side runs, nothing is drawn). Every call succeeds; names and objects are counters. */
#include <stdint.h>
#include <string.h>
typedef unsigned int GLuint, GLenum, GLbitfield;
typedef int GLint, GLsizei;
typedef float GLfloat, GLclampf;
typedef unsigned char GLboolean, GLubyte;
typedef intptr_t GLintptr, GLsizeiptr;
typedef char GLchar;
static GLuint s_next = 1;
static void gen(GLsizei n, GLuint *o) { for (GLsizei i = 0; i < n; i++) o[i] = s_next++; }
void *eglGetProcAddress(const char *n) { (void)n; return 0; }
void *eglGetDisplay(void *d) { (void)d; return (void *)1; }
unsigned eglInitialize(void *d, GLint *a, GLint *b) { (void)d; if (a) *a = 1; if (b) *b = 4; return 1; }
unsigned eglBindAPI(unsigned a) { (void)a; return 1; }
unsigned eglChooseConfig(void *d, const GLint *a, void **c, GLint n, GLint *k) { (void)d; (void)a; (void)n; if (c) *c = (void *)1; if (k) *k = 1; return 1; }
void *eglCreatePbufferSurface(void *d, void *c, const GLint *a) { (void)d; (void)c; (void)a; return (void *)1; }
void *eglCreateContext(void *d, void *c, void *s, const GLint *a) { (void)d; (void)c; (void)s; (void)a; return (void *)1; }
unsigned eglMakeCurrent(void *d, void *a, void *b, void *c) { (void)d; (void)a; (void)b; (void)c; return 1; }
void glActiveTexture(GLenum t) { (void)t; }
void glAttachShader(GLuint p, GLuint s) { (void)p; (void)s; }
void glBindAttribLocation(GLuint p, GLuint i, const GLchar *n) { (void)p; (void)i; (void)n; }
void glBindBuffer(GLenum t, GLuint b) { (void)t; (void)b; }
void glBindFramebuffer(GLenum t, GLuint b) { (void)t; (void)b; }
void glBindRenderbuffer(GLenum t, GLuint b) { (void)t; (void)b; }
void glBindTexture(GLenum t, GLuint b) { (void)t; (void)b; }
void glBlendEquationSeparate(GLenum a, GLenum b) { (void)a; (void)b; }
void glBlendFuncSeparate(GLenum a, GLenum b, GLenum c, GLenum d) { (void)a; (void)b; (void)c; (void)d; }
void glBufferData(GLenum t, GLsizeiptr n, const void *d, GLenum u) { (void)t; (void)n; (void)d; (void)u; }
void glBufferSubData(GLenum t, GLintptr o, GLsizeiptr n, const void *d) { (void)t; (void)o; (void)n; (void)d; }
GLenum glCheckFramebufferStatus(GLenum t) { (void)t; return 0x8CD5; }   /* GL_FRAMEBUFFER_COMPLETE */
void glClear(GLbitfield m) { (void)m; }
void glClearColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a) { (void)r; (void)g; (void)b; (void)a; }
void glClearDepthf(GLclampf d) { (void)d; }
void glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) { (void)r; (void)g; (void)b; (void)a; }
void glCompileShader(GLuint s) { (void)s; }
GLuint glCreateProgram(void) { return s_next++; }
GLuint glCreateShader(GLenum t) { (void)t; return s_next++; }
void glCullFace(GLenum m) { (void)m; }
void glDeleteFramebuffers(GLsizei n, const GLuint *o) { (void)n; (void)o; }
void glDeleteProgram(GLuint p) { (void)p; }
void glDeleteRenderbuffers(GLsizei n, const GLuint *o) { (void)n; (void)o; }
void glDeleteShader(GLuint s) { (void)s; }
void glDeleteTextures(GLsizei n, const GLuint *o) { (void)n; (void)o; }
void glDepthFunc(GLenum f) { (void)f; }
void glDepthMask(GLboolean f) { (void)f; }
void glDisable(GLenum c) { (void)c; }
void glDisableVertexAttribArray(GLuint i) { (void)i; }
void glDrawArrays(GLenum m, GLint f, GLsizei n) { (void)m; (void)f; (void)n; }
void glDrawElements(GLenum m, GLsizei n, GLenum t, const void *i) { (void)m; (void)n; (void)t; (void)i; }
void glEnable(GLenum c) { (void)c; }
void glEnableVertexAttribArray(GLuint i) { (void)i; }
void glFramebufferRenderbuffer(GLenum a, GLenum b, GLenum c, GLuint d) { (void)a; (void)b; (void)c; (void)d; }
void glFramebufferTexture2D(GLenum a, GLenum b, GLenum c, GLuint d, GLint e) { (void)a; (void)b; (void)c; (void)d; (void)e; }
void glFrontFace(GLenum m) { (void)m; }
void glGenBuffers(GLsizei n, GLuint *o) { gen(n, o); }
void glGenFramebuffers(GLsizei n, GLuint *o) { gen(n, o); }
void glGenRenderbuffers(GLsizei n, GLuint *o) { gen(n, o); }
void glGenTextures(GLsizei n, GLuint *o) { gen(n, o); }
void glGenerateMipmap(GLenum t) { (void)t; }
GLenum glGetError(void) { return 0; }
void glGetProgramInfoLog(GLuint p, GLsizei n, GLsizei *l, GLchar *s) { (void)p; if (l) *l = 0; if (s && n) s[0] = 0; }
void glGetProgramiv(GLuint p, GLenum e, GLint *v) { (void)p; (void)e; if (v) *v = 1; }
void glGetShaderInfoLog(GLuint p, GLsizei n, GLsizei *l, GLchar *s) { (void)p; if (l) *l = 0; if (s && n) s[0] = 0; }
void glGetShaderSource(GLuint p, GLsizei n, GLsizei *l, GLchar *s) { (void)p; if (l) *l = 0; if (s && n) s[0] = 0; }
void glGetShaderiv(GLuint p, GLenum e, GLint *v) { (void)p; (void)e; if (v) *v = 1; }
const GLubyte *glGetString(GLenum n) { (void)n; return (const GLubyte *)"armrep stub"; }
GLint glGetUniformLocation(GLuint p, const GLchar *n) { (void)p; (void)n; return 1; }
void glLinkProgram(GLuint p) { (void)p; }
void glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum t, void *d) { (void)x; (void)y; (void)f; (void)t; if (d) memset(d, 0, (size_t)w * (size_t)h * 4); }
void glRenderbufferStorage(GLenum a, GLenum b, GLsizei w, GLsizei h) { (void)a; (void)b; (void)w; (void)h; }
void glScissor(GLint x, GLint y, GLsizei w, GLsizei h) { (void)x; (void)y; (void)w; (void)h; }
void glShaderSource(GLuint s, GLsizei n, const GLchar *const *t, const GLint *l) { (void)s; (void)n; (void)t; (void)l; }
void glTexImage2D(GLenum a, GLint b, GLint c, GLsizei w, GLsizei h, GLint d, GLenum e, GLenum f, const void *p) { (void)a; (void)b; (void)c; (void)w; (void)h; (void)d; (void)e; (void)f; (void)p; }
void glTexParameteri(GLenum a, GLenum b, GLint c) { (void)a; (void)b; (void)c; }
void glTexSubImage2D(GLenum a, GLint b, GLint x, GLint y, GLsizei w, GLsizei h, GLenum e, GLenum f, const void *p) { (void)a; (void)b; (void)x; (void)y; (void)w; (void)h; (void)e; (void)f; (void)p; }
void glUniform1f(GLint l, GLfloat a) { (void)l; (void)a; }
void glUniform1i(GLint l, GLint a) { (void)l; (void)a; }
void glUniform2f(GLint l, GLfloat a, GLfloat b) { (void)l; (void)a; (void)b; }
void glUniform3f(GLint l, GLfloat a, GLfloat b, GLfloat c) { (void)l; (void)a; (void)b; (void)c; }
void glUniform4f(GLint l, GLfloat a, GLfloat b, GLfloat c, GLfloat d) { (void)l; (void)a; (void)b; (void)c; (void)d; }
void glUseProgram(GLuint p) { (void)p; }
void glVertexAttribPointer(GLuint i, GLint n, GLenum t, GLboolean m, GLsizei s, const void *p) { (void)i; (void)n; (void)t; (void)m; (void)s; (void)p; }
void glViewport(GLint x, GLint y, GLsizei w, GLsizei h) { (void)x; (void)y; (void)w; (void)h; }
