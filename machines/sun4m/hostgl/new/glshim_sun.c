/*
 * Sun's vertex macros.
 *
 * Sun's GL/gl.h makes macros of glVertex, glNormal, glColor, glTexCoord and
 * glIndex (GL/glmacros.h, unless SUN_OGL_NO_VERTEX_MACROS is set): a program
 * built with it, and Sun's libGLU, call these through a table of functions,
 * sunOglCurPrimTablePtr, with sunOglCurrentContext as the first argument.
 * So this library has that table too: each slot calls the function of that
 * name here. The slots of GL_SUN_vertex make the calls that they stand for;
 * those of GL_SUN_triangle_list do nothing, as the host has no such thing
 * (and the extension string does not offer either).
 *
 * Made by gen_sun.py from the table's declaration in Sun OpenGL 1.2 for
 * Solaris: the order of the slots must stay as it is there.
 */
#ifndef SUN_OGL_NO_VERTEX_MACROS
#define SUN_OGL_NO_VERTEX_MACROS
#endif
#include <GL/gl.h>

typedef void *ctx_t;

static void
sun_Vertex3f(ctx_t x, GLfloat a, GLfloat b, GLfloat c)
{
	(void)x;
	glVertex3f(a, b, c);
}

static void
sun_Vertex3fv(ctx_t x, const GLfloat *a)
{
	(void)x;
	glVertex3fv(a);
}

static void
sun_Vertex3d(ctx_t x, GLdouble a, GLdouble b, GLdouble c)
{
	(void)x;
	glVertex3d(a, b, c);
}

static void
sun_Vertex3dv(ctx_t x, const GLdouble *a)
{
	(void)x;
	glVertex3dv(a);
}

static void
sun_Normal3f(ctx_t x, GLfloat a, GLfloat b, GLfloat c)
{
	(void)x;
	glNormal3f(a, b, c);
}

static void
sun_Normal3fv(ctx_t x, const GLfloat *a)
{
	(void)x;
	glNormal3fv(a);
}

static void
sun_Normal3d(ctx_t x, GLdouble a, GLdouble b, GLdouble c)
{
	(void)x;
	glNormal3d(a, b, c);
}

static void
sun_Normal3dv(ctx_t x, const GLdouble *a)
{
	(void)x;
	glNormal3dv(a);
}

static void
sun_Color3f(ctx_t x, GLfloat a, GLfloat b, GLfloat c)
{
	(void)x;
	glColor3f(a, b, c);
}

static void
sun_Color3fv(ctx_t x, const GLfloat *a)
{
	(void)x;
	glColor3fv(a);
}

static void
sun_Color3d(ctx_t x, GLdouble a, GLdouble b, GLdouble c)
{
	(void)x;
	glColor3d(a, b, c);
}

static void
sun_Color3dv(ctx_t x, const GLdouble *a)
{
	(void)x;
	glColor3dv(a);
}

static void
sun_Vertex4f(ctx_t x, GLfloat a, GLfloat b, GLfloat c, GLfloat d)
{
	(void)x;
	glVertex4f(a, b, c, d);
}

static void
sun_Vertex4fv(ctx_t x, const GLfloat *a)
{
	(void)x;
	glVertex4fv(a);
}

static void
sun_Vertex4d(ctx_t x, GLdouble a, GLdouble b, GLdouble c, GLdouble d)
{
	(void)x;
	glVertex4d(a, b, c, d);
}

static void
sun_Vertex4dv(ctx_t x, const GLdouble *a)
{
	(void)x;
	glVertex4dv(a);
}

static void
sun_Color4d(ctx_t x, GLdouble a, GLdouble b, GLdouble c, GLdouble d)
{
	(void)x;
	glColor4d(a, b, c, d);
}

static void
sun_Color4dv(ctx_t x, const GLdouble *a)
{
	(void)x;
	glColor4dv(a);
}

static void
sun_Color4f(ctx_t x, GLfloat a, GLfloat b, GLfloat c, GLfloat d)
{
	(void)x;
	glColor4f(a, b, c, d);
}

static void
sun_Color4fv(ctx_t x, const GLfloat *a)
{
	(void)x;
	glColor4fv(a);
}

static void
sun_TexCoord3f(ctx_t x, GLfloat a, GLfloat b, GLfloat c)
{
	(void)x;
	glTexCoord3f(a, b, c);
}

static void
sun_TexCoord3fv(ctx_t x, const GLfloat *a)
{
	(void)x;
	glTexCoord3fv(a);
}

static void
sun_TexCoord3d(ctx_t x, GLdouble a, GLdouble b, GLdouble c)
{
	(void)x;
	glTexCoord3d(a, b, c);
}

static void
sun_TexCoord3dv(ctx_t x, const GLdouble *a)
{
	(void)x;
	glTexCoord3dv(a);
}

static void
sun_TexCoord4f(ctx_t x, GLfloat a, GLfloat b, GLfloat c, GLfloat d)
{
	(void)x;
	glTexCoord4f(a, b, c, d);
}

static void
sun_TexCoord4fv(ctx_t x, const GLfloat *a)
{
	(void)x;
	glTexCoord4fv(a);
}

static void
sun_TexCoord4d(ctx_t x, GLdouble a, GLdouble b, GLdouble c, GLdouble d)
{
	(void)x;
	glTexCoord4d(a, b, c, d);
}

static void
sun_TexCoord4dv(ctx_t x, const GLdouble *a)
{
	(void)x;
	glTexCoord4dv(a);
}

static void
sun_TexCoord2f(ctx_t x, GLfloat a, GLfloat b)
{
	(void)x;
	glTexCoord2f(a, b);
}

static void
sun_TexCoord2fv(ctx_t x, const GLfloat *a)
{
	(void)x;
	glTexCoord2fv(a);
}

static void
sun_TexCoord2d(ctx_t x, GLdouble a, GLdouble b)
{
	(void)x;
	glTexCoord2d(a, b);
}

static void
sun_TexCoord2dv(ctx_t x, const GLdouble *a)
{
	(void)x;
	glTexCoord2dv(a);
}

static void
sun_Vertex2f(ctx_t x, GLfloat a, GLfloat b)
{
	(void)x;
	glVertex2f(a, b);
}

static void
sun_Vertex2fv(ctx_t x, const GLfloat *a)
{
	(void)x;
	glVertex2fv(a);
}

static void
sun_Vertex2d(ctx_t x, GLdouble a, GLdouble b)
{
	(void)x;
	glVertex2d(a, b);
}

static void
sun_Vertex2dv(ctx_t x, const GLdouble *a)
{
	(void)x;
	glVertex2dv(a);
}

static void
sun_Vertex2i(ctx_t x, GLint a, GLint b)
{
	(void)x;
	glVertex2i(a, b);
}

static void
sun_Vertex2iv(ctx_t x, const GLint *a)
{
	(void)x;
	glVertex2iv(a);
}

static void
sun_Vertex2s(ctx_t x, GLshort a, GLshort b)
{
	(void)x;
	glVertex2s(a, b);
}

static void
sun_Vertex2sv(ctx_t x, const GLshort *a)
{
	(void)x;
	glVertex2sv(a);
}

static void
sun_Indexf(ctx_t x, GLfloat a)
{
	(void)x;
	glIndexf(a);
}

static void
sun_Indexfv(ctx_t x, const GLfloat *a)
{
	(void)x;
	glIndexfv(a);
}

static void
sun_Indexd(ctx_t x, GLdouble a)
{
	(void)x;
	glIndexd(a);
}

static void
sun_Indexdv(ctx_t x, const GLdouble *a)
{
	(void)x;
	glIndexdv(a);
}

static void
sun_Indexi(ctx_t x, GLint a)
{
	(void)x;
	glIndexi(a);
}

static void
sun_Indexiv(ctx_t x, const GLint *a)
{
	(void)x;
	glIndexiv(a);
}

static void
sun_Indexs(ctx_t x, GLshort a)
{
	(void)x;
	glIndexs(a);
}

static void
sun_Indexsv(ctx_t x, const GLshort *a)
{
	(void)x;
	glIndexsv(a);
}

static void
sun_Indexub(ctx_t x, GLubyte a)
{
	(void)x;
	glIndexub(a);
}

static void
sun_Indexubv(ctx_t x, const GLubyte *a)
{
	(void)x;
	glIndexubv(a);
}

static void
sun_Vertex3i(ctx_t x, GLint a, GLint b, GLint c)
{
	(void)x;
	glVertex3i(a, b, c);
}

static void
sun_Vertex3iv(ctx_t x, const GLint *a)
{
	(void)x;
	glVertex3iv(a);
}

static void
sun_Vertex3s(ctx_t x, GLshort a, GLshort b, GLshort c)
{
	(void)x;
	glVertex3s(a, b, c);
}

static void
sun_Vertex3sv(ctx_t x, const GLshort *a)
{
	(void)x;
	glVertex3sv(a);
}

static void
sun_Vertex4i(ctx_t x, GLint a, GLint b, GLint c, GLint d)
{
	(void)x;
	glVertex4i(a, b, c, d);
}

static void
sun_Vertex4iv(ctx_t x, const GLint *a)
{
	(void)x;
	glVertex4iv(a);
}

static void
sun_Vertex4s(ctx_t x, GLshort a, GLshort b, GLshort c, GLshort d)
{
	(void)x;
	glVertex4s(a, b, c, d);
}

static void
sun_Vertex4sv(ctx_t x, const GLshort *a)
{
	(void)x;
	glVertex4sv(a);
}

static void
sun_Normal3i(ctx_t x, GLint a, GLint b, GLint c)
{
	(void)x;
	glNormal3i(a, b, c);
}

static void
sun_Normal3iv(ctx_t x, const GLint *a)
{
	(void)x;
	glNormal3iv(a);
}

static void
sun_Normal3s(ctx_t x, GLshort a, GLshort b, GLshort c)
{
	(void)x;
	glNormal3s(a, b, c);
}

static void
sun_Normal3sv(ctx_t x, const GLshort *a)
{
	(void)x;
	glNormal3sv(a);
}

static void
sun_Normal3b(ctx_t x, GLbyte a, GLbyte b, GLbyte c)
{
	(void)x;
	glNormal3b(a, b, c);
}

static void
sun_Normal3bv(ctx_t x, const GLbyte *a)
{
	(void)x;
	glNormal3bv(a);
}

static void
sun_Color3i(ctx_t x, GLint a, GLint b, GLint c)
{
	(void)x;
	glColor3i(a, b, c);
}

static void
sun_Color3iv(ctx_t x, const GLint *a)
{
	(void)x;
	glColor3iv(a);
}

static void
sun_Color3s(ctx_t x, GLshort a, GLshort b, GLshort c)
{
	(void)x;
	glColor3s(a, b, c);
}

static void
sun_Color3sv(ctx_t x, const GLshort *a)
{
	(void)x;
	glColor3sv(a);
}

static void
sun_Color3b(ctx_t x, GLbyte a, GLbyte b, GLbyte c)
{
	(void)x;
	glColor3b(a, b, c);
}

static void
sun_Color3bv(ctx_t x, const GLbyte *a)
{
	(void)x;
	glColor3bv(a);
}

static void
sun_Color3ub(ctx_t x, GLubyte a, GLubyte b, GLubyte c)
{
	(void)x;
	glColor3ub(a, b, c);
}

static void
sun_Color3ubv(ctx_t x, const GLubyte *a)
{
	(void)x;
	glColor3ubv(a);
}

static void
sun_Color3ui(ctx_t x, GLuint a, GLuint b, GLuint c)
{
	(void)x;
	glColor3ui(a, b, c);
}

static void
sun_Color3uiv(ctx_t x, const GLuint *a)
{
	(void)x;
	glColor3uiv(a);
}

static void
sun_Color3us(ctx_t x, GLushort a, GLushort b, GLushort c)
{
	(void)x;
	glColor3us(a, b, c);
}

static void
sun_Color3usv(ctx_t x, const GLushort *a)
{
	(void)x;
	glColor3usv(a);
}

static void
sun_Color4b(ctx_t x, GLbyte a, GLbyte b, GLbyte c, GLbyte d)
{
	(void)x;
	glColor4b(a, b, c, d);
}

static void
sun_Color4bv(ctx_t x, const GLbyte *a)
{
	(void)x;
	glColor4bv(a);
}

static void
sun_Color4i(ctx_t x, GLint a, GLint b, GLint c, GLint d)
{
	(void)x;
	glColor4i(a, b, c, d);
}

static void
sun_Color4iv(ctx_t x, const GLint *a)
{
	(void)x;
	glColor4iv(a);
}

static void
sun_Color4s(ctx_t x, GLshort a, GLshort b, GLshort c, GLshort d)
{
	(void)x;
	glColor4s(a, b, c, d);
}

static void
sun_Color4sv(ctx_t x, const GLshort *a)
{
	(void)x;
	glColor4sv(a);
}

static void
sun_Color4ub(ctx_t x, GLubyte a, GLubyte b, GLubyte c, GLubyte d)
{
	(void)x;
	glColor4ub(a, b, c, d);
}

static void
sun_Color4ubv(ctx_t x, const GLubyte *a)
{
	(void)x;
	glColor4ubv(a);
}

static void
sun_Color4ui(ctx_t x, GLuint a, GLuint b, GLuint c, GLuint d)
{
	(void)x;
	glColor4ui(a, b, c, d);
}

static void
sun_Color4uiv(ctx_t x, const GLuint *a)
{
	(void)x;
	glColor4uiv(a);
}

static void
sun_Color4us(ctx_t x, GLushort a, GLushort b, GLushort c, GLushort d)
{
	(void)x;
	glColor4us(a, b, c, d);
}

static void
sun_Color4usv(ctx_t x, const GLushort *a)
{
	(void)x;
	glColor4usv(a);
}

static void
sun_TexCoord1f(ctx_t x, GLfloat a)
{
	(void)x;
	glTexCoord1f(a);
}

static void
sun_TexCoord1fv(ctx_t x, const GLfloat *a)
{
	(void)x;
	glTexCoord1fv(a);
}

static void
sun_TexCoord1d(ctx_t x, GLdouble a)
{
	(void)x;
	glTexCoord1d(a);
}

static void
sun_TexCoord1dv(ctx_t x, const GLdouble *a)
{
	(void)x;
	glTexCoord1dv(a);
}

static void
sun_TexCoord2s(ctx_t x, GLshort a, GLshort b)
{
	(void)x;
	glTexCoord2s(a, b);
}

static void
sun_TexCoord2sv(ctx_t x, const GLshort *a)
{
	(void)x;
	glTexCoord2sv(a);
}

static void
sun_TexCoord2i(ctx_t x, GLint a, GLint b)
{
	(void)x;
	glTexCoord2i(a, b);
}

static void
sun_TexCoord2iv(ctx_t x, const GLint *a)
{
	(void)x;
	glTexCoord2iv(a);
}

static void
sun_TexCoord1s(ctx_t x, GLshort a)
{
	(void)x;
	glTexCoord1s(a);
}

static void
sun_TexCoord1sv(ctx_t x, const GLshort *a)
{
	(void)x;
	glTexCoord1sv(a);
}

static void
sun_TexCoord1i(ctx_t x, GLint a)
{
	(void)x;
	glTexCoord1i(a);
}

static void
sun_TexCoord1iv(ctx_t x, const GLint *a)
{
	(void)x;
	glTexCoord1iv(a);
}

static void
sun_TexCoord3s(ctx_t x, GLshort a, GLshort b, GLshort c)
{
	(void)x;
	glTexCoord3s(a, b, c);
}

static void
sun_TexCoord3sv(ctx_t x, const GLshort *a)
{
	(void)x;
	glTexCoord3sv(a);
}

static void
sun_TexCoord3i(ctx_t x, GLint a, GLint b, GLint c)
{
	(void)x;
	glTexCoord3i(a, b, c);
}

static void
sun_TexCoord3iv(ctx_t x, const GLint *a)
{
	(void)x;
	glTexCoord3iv(a);
}

static void
sun_TexCoord4s(ctx_t x, GLshort a, GLshort b, GLshort c, GLshort d)
{
	(void)x;
	glTexCoord4s(a, b, c, d);
}

static void
sun_TexCoord4sv(ctx_t x, const GLshort *a)
{
	(void)x;
	glTexCoord4sv(a);
}

static void
sun_TexCoord4i(ctx_t x, GLint a, GLint b, GLint c, GLint d)
{
	(void)x;
	glTexCoord4i(a, b, c, d);
}

static void
sun_TexCoord4iv(ctx_t x, const GLint *a)
{
	(void)x;
	glTexCoord4iv(a);
}

static void
sun_Color4ubVertex2fSUN(ctx_t x, GLubyte a, GLubyte b, GLubyte c, GLubyte d, GLfloat e, GLfloat f)
{
	(void)x;
	glColor4ub(a, b, c, d);
	glVertex2f(e, f);
}

static void
sun_Color4ubVertex2fvSUN(ctx_t x, const GLubyte *a, const GLfloat *b)
{
	(void)x;
	glColor4ubv(a);
	glVertex2fv(b);
}

static void
sun_Color4ubVertex3fSUN(ctx_t x, GLubyte a, GLubyte b, GLubyte c, GLubyte d, GLfloat e, GLfloat f, GLfloat g)
{
	(void)x;
	glColor4ub(a, b, c, d);
	glVertex3f(e, f, g);
}

static void
sun_Color4ubVertex3fvSUN(ctx_t x, const GLubyte *a, const GLfloat *b)
{
	(void)x;
	glColor4ubv(a);
	glVertex3fv(b);
}

static void
sun_Color3fVertex3fSUN(ctx_t x, GLfloat a, GLfloat b, GLfloat c, GLfloat d, GLfloat e, GLfloat f)
{
	(void)x;
	glColor3f(a, b, c);
	glVertex3f(d, e, f);
}

static void
sun_Color3fVertex3fvSUN(ctx_t x, const GLfloat *a, const GLfloat *b)
{
	(void)x;
	glColor3fv(a);
	glVertex3fv(b);
}

static void
sun_Normal3fVertex3fSUN(ctx_t x, GLfloat a, GLfloat b, GLfloat c, GLfloat d, GLfloat e, GLfloat f)
{
	(void)x;
	glNormal3f(a, b, c);
	glVertex3f(d, e, f);
}

static void
sun_Normal3fVertex3fvSUN(ctx_t x, const GLfloat *a, const GLfloat *b)
{
	(void)x;
	glNormal3fv(a);
	glVertex3fv(b);
}

static void
sun_Color4fNormal3fVertex3fSUN(ctx_t x, GLfloat a, GLfloat b, GLfloat c, GLfloat d, GLfloat e, GLfloat f, GLfloat g, GLfloat h, GLfloat i, GLfloat j)
{
	(void)x;
	glColor4f(a, b, c, d);
	glNormal3f(e, f, g);
	glVertex3f(h, i, j);
}

static void
sun_Color4fNormal3fVertex3fvSUN(ctx_t x, const GLfloat *a, const GLfloat *b, const GLfloat *c)
{
	(void)x;
	glColor4fv(a);
	glNormal3fv(b);
	glVertex3fv(c);
}

static void
sun_TexCoord2fVertex3fSUN(ctx_t x, GLfloat a, GLfloat b, GLfloat c, GLfloat d, GLfloat e)
{
	(void)x;
	glTexCoord2f(a, b);
	glVertex3f(c, d, e);
}

static void
sun_TexCoord2fVertex3fvSUN(ctx_t x, const GLfloat *a, const GLfloat *b)
{
	(void)x;
	glTexCoord2fv(a);
	glVertex3fv(b);
}

static void
sun_TexCoord4fVertex4fSUN(ctx_t x, GLfloat a, GLfloat b, GLfloat c, GLfloat d, GLfloat e, GLfloat f, GLfloat g, GLfloat h)
{
	(void)x;
	glTexCoord4f(a, b, c, d);
	glVertex4f(e, f, g, h);
}

static void
sun_TexCoord4fVertex4fvSUN(ctx_t x, const GLfloat *a, const GLfloat *b)
{
	(void)x;
	glTexCoord4fv(a);
	glVertex4fv(b);
}

static void
sun_TexCoord2fColor4ubVertex3fSUN(ctx_t x, GLfloat a, GLfloat b, GLubyte c, GLubyte d, GLubyte e, GLubyte f, GLfloat g, GLfloat h, GLfloat i)
{
	(void)x;
	glTexCoord2f(a, b);
	glColor4ub(c, d, e, f);
	glVertex3f(g, h, i);
}

static void
sun_TexCoord2fColor4ubVertex3fvSUN(ctx_t x, const GLfloat *a, const GLubyte *b, const GLfloat *c)
{
	(void)x;
	glTexCoord2fv(a);
	glColor4ubv(b);
	glVertex3fv(c);
}

static void
sun_TexCoord2fColor3fVertex3fSUN(ctx_t x, GLfloat a, GLfloat b, GLfloat c, GLfloat d, GLfloat e, GLfloat f, GLfloat g, GLfloat h)
{
	(void)x;
	glTexCoord2f(a, b);
	glColor3f(c, d, e);
	glVertex3f(f, g, h);
}

static void
sun_TexCoord2fColor3fVertex3fvSUN(ctx_t x, const GLfloat *a, const GLfloat *b, const GLfloat *c)
{
	(void)x;
	glTexCoord2fv(a);
	glColor3fv(b);
	glVertex3fv(c);
}

static void
sun_TexCoord2fNormal3fVertex3fSUN(ctx_t x, GLfloat a, GLfloat b, GLfloat c, GLfloat d, GLfloat e, GLfloat f, GLfloat g, GLfloat h)
{
	(void)x;
	glTexCoord2f(a, b);
	glNormal3f(c, d, e);
	glVertex3f(f, g, h);
}

static void
sun_TexCoord2fNormal3fVertex3fvSUN(ctx_t x, const GLfloat *a, const GLfloat *b, const GLfloat *c)
{
	(void)x;
	glTexCoord2fv(a);
	glNormal3fv(b);
	glVertex3fv(c);
}

static void
sun_TexCoord2fColor4fNormal3fVertex3fSUN(ctx_t x, GLfloat a, GLfloat b, GLfloat c, GLfloat d, GLfloat e, GLfloat f, GLfloat g, GLfloat h, GLfloat i, GLfloat j, GLfloat k, GLfloat l)
{
	(void)x;
	glTexCoord2f(a, b);
	glColor4f(c, d, e, f);
	glNormal3f(g, h, i);
	glVertex3f(j, k, l);
}

static void
sun_TexCoord2fColor4fNormal3fVertex3fvSUN(ctx_t x, const GLfloat *a, const GLfloat *b, const GLfloat *c, const GLfloat *d)
{
	(void)x;
	glTexCoord2fv(a);
	glColor4fv(b);
	glNormal3fv(c);
	glVertex3fv(d);
}

static void
sun_TexCoord4fColor4fNormal3fVertex4fSUN(ctx_t x, GLfloat a, GLfloat b, GLfloat c, GLfloat d, GLfloat e, GLfloat f, GLfloat g, GLfloat h, GLfloat i, GLfloat j, GLfloat k, GLfloat l, GLfloat m, GLfloat n, GLfloat o)
{
	(void)x;
	glTexCoord4f(a, b, c, d);
	glColor4f(e, f, g, h);
	glNormal3f(i, j, k);
	glVertex4f(l, m, n, o);
}

static void
sun_TexCoord4fColor4fNormal3fVertex4fvSUN(ctx_t x, const GLfloat *a, const GLfloat *b, const GLfloat *c, const GLfloat *d)
{
	(void)x;
	glTexCoord4fv(a);
	glColor4fv(b);
	glNormal3fv(c);
	glVertex4fv(d);
}

static void
sun_ReplacementCodeuiVertex3fSUN(ctx_t x, GLuint a, GLfloat b, GLfloat c, GLfloat d)
{
	(void)x;
	(void)a; (void)b; (void)c; (void)d;
}

static void
sun_ReplacementCodeuiVertex3fvSUN(ctx_t x, const GLuint *a, const GLfloat *b)
{
	(void)x;
	(void)a; (void)b;
}

static void
sun_ReplacementCodeuiColor4ubVertex3fSUN(ctx_t x, GLuint a, GLubyte b, GLubyte c, GLubyte d, GLubyte e, GLfloat f, GLfloat g, GLfloat h)
{
	(void)x;
	(void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)h;
}

static void
sun_ReplacementCodeuiColor4ubVertex3fvSUN(ctx_t x, const GLuint *a, const GLubyte *b, const GLfloat *c)
{
	(void)x;
	(void)a; (void)b; (void)c;
}

static void
sun_ReplacementCodeuiColor3fVertex3fSUN(ctx_t x, GLuint a, GLfloat b, GLfloat c, GLfloat d, GLfloat e, GLfloat f, GLfloat g)
{
	(void)x;
	(void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g;
}

static void
sun_ReplacementCodeuiColor3fVertex3fvSUN(ctx_t x, const GLuint *a, const GLfloat *b, const GLfloat *c)
{
	(void)x;
	(void)a; (void)b; (void)c;
}

static void
sun_ReplacementCodeuiNormal3fVertex3fSUN(ctx_t x, GLuint a, GLfloat b, GLfloat c, GLfloat d, GLfloat e, GLfloat f, GLfloat g)
{
	(void)x;
	(void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g;
}

static void
sun_ReplacementCodeuiNormal3fVertex3fvSUN(ctx_t x, const GLuint *a, const GLfloat *b, const GLfloat *c)
{
	(void)x;
	(void)a; (void)b; (void)c;
}

static void
sun_ReplacementCodeuiColor4fNormal3fVertex3fSUN(ctx_t x, GLuint a, GLfloat b, GLfloat c, GLfloat d, GLfloat e, GLfloat f, GLfloat g, GLfloat h, GLfloat i, GLfloat j, GLfloat k)
{
	(void)x;
	(void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)h; (void)i; (void)j; (void)k;
}

static void
sun_ReplacementCodeuiColor4fNormal3fVertex3fvSUN(ctx_t x, const GLuint *a, const GLfloat *b, const GLfloat *c, const GLfloat *d)
{
	(void)x;
	(void)a; (void)b; (void)c; (void)d;
}

static void
sun_ReplacementCodeuiTexCoord2fVertex3fSUN(ctx_t x, GLuint a, GLfloat b, GLfloat c, GLfloat d, GLfloat e, GLfloat f)
{
	(void)x;
	(void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
}

static void
sun_ReplacementCodeuiTexCoord2fVertex3fvSUN(ctx_t x, const GLuint *a, const GLfloat *b, const GLfloat *c)
{
	(void)x;
	(void)a; (void)b; (void)c;
}

static void
sun_ReplacementCodeuiTexCoord2fNormal3fVertex3fSUN(ctx_t x, GLuint a, GLfloat b, GLfloat c, GLfloat d, GLfloat e, GLfloat f, GLfloat g, GLfloat h, GLfloat i)
{
	(void)x;
	(void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)h; (void)i;
}

static void
sun_ReplacementCodeuiTexCoord2fNormal3fVertex3fvSUN(ctx_t x, const GLuint *a, const GLfloat *b, const GLfloat *c, const GLfloat *d)
{
	(void)x;
	(void)a; (void)b; (void)c; (void)d;
}

static void
sun_ReplacementCodeuiTexCoord2fColor4fNormal3fVertex3fSUN(ctx_t x, GLuint a, GLfloat b, GLfloat c, GLfloat d, GLfloat e, GLfloat f, GLfloat g, GLfloat h, GLfloat i, GLfloat j, GLfloat k, GLfloat l, GLfloat m)
{
	(void)x;
	(void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)h; (void)i; (void)j; (void)k; (void)l; (void)m;
}

static void
sun_ReplacementCodeuiTexCoord2fColor4fNormal3fVertex3fvSUN(ctx_t x, const GLuint *a, const GLfloat *b, const GLfloat *c, const GLfloat *d, const GLfloat *e)
{
	(void)x;
	(void)a; (void)b; (void)c; (void)d; (void)e;
}

static void
sun_ReplacementCodeuiSUN(ctx_t x, GLuint a)
{
	(void)x;
	(void)a;
}

static void
sun_ReplacementCodeusSUN(ctx_t x, GLushort a)
{
	(void)x;
	(void)a;
}

static void
sun_ReplacementCodeubSUN(ctx_t x, GLubyte a)
{
	(void)x;
	(void)a;
}

static void
sun_ReplacementCodeuivSUN(ctx_t x, GLuint *a)
{
	(void)x;
	(void)a;
}

static void
sun_ReplacementCodeusvSUN(ctx_t x, GLushort *a)
{
	(void)x;
	(void)a;
}

static void
sun_ReplacementCodeubvSUN(ctx_t x, GLubyte *a)
{
	(void)x;
	(void)a;
}

/* 10 more slots that Sun left unused */
static void
sun_unused(ctx_t x)
{
	(void)x;
}

static void (*const sun_table[])(void) = {
	(void (*)(void))sun_Vertex3f,
	(void (*)(void))sun_Vertex3fv,
	(void (*)(void))sun_Vertex3d,
	(void (*)(void))sun_Vertex3dv,
	(void (*)(void))sun_Normal3f,
	(void (*)(void))sun_Normal3fv,
	(void (*)(void))sun_Normal3d,
	(void (*)(void))sun_Normal3dv,
	(void (*)(void))sun_Color3f,
	(void (*)(void))sun_Color3fv,
	(void (*)(void))sun_Color3d,
	(void (*)(void))sun_Color3dv,
	(void (*)(void))sun_Vertex4f,
	(void (*)(void))sun_Vertex4fv,
	(void (*)(void))sun_Vertex4d,
	(void (*)(void))sun_Vertex4dv,
	(void (*)(void))sun_Color4d,
	(void (*)(void))sun_Color4dv,
	(void (*)(void))sun_Color4f,
	(void (*)(void))sun_Color4fv,
	(void (*)(void))sun_TexCoord3f,
	(void (*)(void))sun_TexCoord3fv,
	(void (*)(void))sun_TexCoord3d,
	(void (*)(void))sun_TexCoord3dv,
	(void (*)(void))sun_TexCoord4f,
	(void (*)(void))sun_TexCoord4fv,
	(void (*)(void))sun_TexCoord4d,
	(void (*)(void))sun_TexCoord4dv,
	(void (*)(void))sun_TexCoord2f,
	(void (*)(void))sun_TexCoord2fv,
	(void (*)(void))sun_TexCoord2d,
	(void (*)(void))sun_TexCoord2dv,
	(void (*)(void))sun_Vertex2f,
	(void (*)(void))sun_Vertex2fv,
	(void (*)(void))sun_Vertex2d,
	(void (*)(void))sun_Vertex2dv,
	(void (*)(void))sun_Vertex2i,
	(void (*)(void))sun_Vertex2iv,
	(void (*)(void))sun_Vertex2s,
	(void (*)(void))sun_Vertex2sv,
	(void (*)(void))sun_Indexf,
	(void (*)(void))sun_Indexfv,
	(void (*)(void))sun_Indexd,
	(void (*)(void))sun_Indexdv,
	(void (*)(void))sun_Indexi,
	(void (*)(void))sun_Indexiv,
	(void (*)(void))sun_Indexs,
	(void (*)(void))sun_Indexsv,
	(void (*)(void))sun_Indexub,
	(void (*)(void))sun_Indexubv,
	(void (*)(void))sun_Vertex3i,
	(void (*)(void))sun_Vertex3iv,
	(void (*)(void))sun_Vertex3s,
	(void (*)(void))sun_Vertex3sv,
	(void (*)(void))sun_Vertex4i,
	(void (*)(void))sun_Vertex4iv,
	(void (*)(void))sun_Vertex4s,
	(void (*)(void))sun_Vertex4sv,
	(void (*)(void))sun_Normal3i,
	(void (*)(void))sun_Normal3iv,
	(void (*)(void))sun_Normal3s,
	(void (*)(void))sun_Normal3sv,
	(void (*)(void))sun_Normal3b,
	(void (*)(void))sun_Normal3bv,
	(void (*)(void))sun_Color3i,
	(void (*)(void))sun_Color3iv,
	(void (*)(void))sun_Color3s,
	(void (*)(void))sun_Color3sv,
	(void (*)(void))sun_Color3b,
	(void (*)(void))sun_Color3bv,
	(void (*)(void))sun_Color3ub,
	(void (*)(void))sun_Color3ubv,
	(void (*)(void))sun_Color3ui,
	(void (*)(void))sun_Color3uiv,
	(void (*)(void))sun_Color3us,
	(void (*)(void))sun_Color3usv,
	(void (*)(void))sun_Color4b,
	(void (*)(void))sun_Color4bv,
	(void (*)(void))sun_Color4i,
	(void (*)(void))sun_Color4iv,
	(void (*)(void))sun_Color4s,
	(void (*)(void))sun_Color4sv,
	(void (*)(void))sun_Color4ub,
	(void (*)(void))sun_Color4ubv,
	(void (*)(void))sun_Color4ui,
	(void (*)(void))sun_Color4uiv,
	(void (*)(void))sun_Color4us,
	(void (*)(void))sun_Color4usv,
	(void (*)(void))sun_TexCoord1f,
	(void (*)(void))sun_TexCoord1fv,
	(void (*)(void))sun_TexCoord1d,
	(void (*)(void))sun_TexCoord1dv,
	(void (*)(void))sun_TexCoord2s,
	(void (*)(void))sun_TexCoord2sv,
	(void (*)(void))sun_TexCoord2i,
	(void (*)(void))sun_TexCoord2iv,
	(void (*)(void))sun_TexCoord1s,
	(void (*)(void))sun_TexCoord1sv,
	(void (*)(void))sun_TexCoord1i,
	(void (*)(void))sun_TexCoord1iv,
	(void (*)(void))sun_TexCoord3s,
	(void (*)(void))sun_TexCoord3sv,
	(void (*)(void))sun_TexCoord3i,
	(void (*)(void))sun_TexCoord3iv,
	(void (*)(void))sun_TexCoord4s,
	(void (*)(void))sun_TexCoord4sv,
	(void (*)(void))sun_TexCoord4i,
	(void (*)(void))sun_TexCoord4iv,
	(void (*)(void))sun_Color4ubVertex2fSUN,
	(void (*)(void))sun_Color4ubVertex2fvSUN,
	(void (*)(void))sun_Color4ubVertex3fSUN,
	(void (*)(void))sun_Color4ubVertex3fvSUN,
	(void (*)(void))sun_Color3fVertex3fSUN,
	(void (*)(void))sun_Color3fVertex3fvSUN,
	(void (*)(void))sun_Normal3fVertex3fSUN,
	(void (*)(void))sun_Normal3fVertex3fvSUN,
	(void (*)(void))sun_Color4fNormal3fVertex3fSUN,
	(void (*)(void))sun_Color4fNormal3fVertex3fvSUN,
	(void (*)(void))sun_TexCoord2fVertex3fSUN,
	(void (*)(void))sun_TexCoord2fVertex3fvSUN,
	(void (*)(void))sun_TexCoord4fVertex4fSUN,
	(void (*)(void))sun_TexCoord4fVertex4fvSUN,
	(void (*)(void))sun_TexCoord2fColor4ubVertex3fSUN,
	(void (*)(void))sun_TexCoord2fColor4ubVertex3fvSUN,
	(void (*)(void))sun_TexCoord2fColor3fVertex3fSUN,
	(void (*)(void))sun_TexCoord2fColor3fVertex3fvSUN,
	(void (*)(void))sun_TexCoord2fNormal3fVertex3fSUN,
	(void (*)(void))sun_TexCoord2fNormal3fVertex3fvSUN,
	(void (*)(void))sun_TexCoord2fColor4fNormal3fVertex3fSUN,
	(void (*)(void))sun_TexCoord2fColor4fNormal3fVertex3fvSUN,
	(void (*)(void))sun_TexCoord4fColor4fNormal3fVertex4fSUN,
	(void (*)(void))sun_TexCoord4fColor4fNormal3fVertex4fvSUN,
	(void (*)(void))sun_ReplacementCodeuiVertex3fSUN,
	(void (*)(void))sun_ReplacementCodeuiVertex3fvSUN,
	(void (*)(void))sun_ReplacementCodeuiColor4ubVertex3fSUN,
	(void (*)(void))sun_ReplacementCodeuiColor4ubVertex3fvSUN,
	(void (*)(void))sun_ReplacementCodeuiColor3fVertex3fSUN,
	(void (*)(void))sun_ReplacementCodeuiColor3fVertex3fvSUN,
	(void (*)(void))sun_ReplacementCodeuiNormal3fVertex3fSUN,
	(void (*)(void))sun_ReplacementCodeuiNormal3fVertex3fvSUN,
	(void (*)(void))sun_ReplacementCodeuiColor4fNormal3fVertex3fSUN,
	(void (*)(void))sun_ReplacementCodeuiColor4fNormal3fVertex3fvSUN,
	(void (*)(void))sun_ReplacementCodeuiTexCoord2fVertex3fSUN,
	(void (*)(void))sun_ReplacementCodeuiTexCoord2fVertex3fvSUN,
	(void (*)(void))sun_ReplacementCodeuiTexCoord2fNormal3fVertex3fSUN,
	(void (*)(void))sun_ReplacementCodeuiTexCoord2fNormal3fVertex3fvSUN,
	(void (*)(void))sun_ReplacementCodeuiTexCoord2fColor4fNormal3fVertex3fSUN,
	(void (*)(void))sun_ReplacementCodeuiTexCoord2fColor4fNormal3fVertex3fvSUN,
	(void (*)(void))sun_ReplacementCodeuiSUN,
	(void (*)(void))sun_ReplacementCodeusSUN,
	(void (*)(void))sun_ReplacementCodeubSUN,
	(void (*)(void))sun_ReplacementCodeuivSUN,
	(void (*)(void))sun_ReplacementCodeusvSUN,
	(void (*)(void))sun_ReplacementCodeubvSUN,
	(void (*)(void))sun_unused,
	(void (*)(void))sun_unused,
	(void (*)(void))sun_unused,
	(void (*)(void))sun_unused,
	(void (*)(void))sun_unused,
	(void (*)(void))sun_unused,
	(void (*)(void))sun_unused,
	(void (*)(void))sun_unused,
	(void (*)(void))sun_unused,
	(void (*)(void))sun_unused,
};

static int sun_context;

void *sunOglCurPrimTablePtr = (void *)sun_table;
void *sunOglCurrentContext = &sun_context;
