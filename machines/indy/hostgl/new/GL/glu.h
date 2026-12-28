/* GLU 1.0's tessellator under the names of GLU 1.2 */
#ifndef HGL_COMPAT_GLU_H
#define HGL_COMPAT_GLU_H
#include <GL/gl.h>
#include "/usr/include/GL/glu.h"
#ifndef GLU_TESS_BEGIN
#define GLUtesselator GLUtriangulatorObj
#define GLU_TESS_BEGIN GLU_BEGIN
#define GLU_TESS_VERTEX GLU_VERTEX
#define GLU_TESS_END GLU_END
#define GLU_TESS_EDGE_FLAG GLU_EDGE_FLAG
#define GLU_TESS_COMBINE 100105
#define gluTessBeginPolygon(t, data) gluBeginPolygon(t)
#define gluTessBeginContour(t) ((void)0)
#define gluTessEndContour(t) ((void)0)
#define gluTessEndPolygon(t) gluEndPolygon(t)
#endif
#endif
