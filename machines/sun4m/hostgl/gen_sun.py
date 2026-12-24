#!/usr/bin/env python3
# Make glshim_sun.c from the OglPrimTable of Sun's GL/glmacros.h (Sun OpenGL 1.2):
# the slots of the table in their order, each with its parameter types.
# usage: gen_sun.py glmacros.h > glshim_sun.c
import re, sys
src = open(sys.argv[1]).read()
body = src[src.index('typedef struct OglPrimTableRec'):src.index('} OglPrimTable;')]
body = re.sub(r'/\*.*?\*/', '', body, flags=re.S)
slots = []
for m in re.finditer(r'GLvoid\s*\(\*(\w+)\)\s*\((.*?)\)\s*;', body, flags=re.S):
    name, params = m.group(1), ' '.join(m.group(2).split())
    if name == 'unused':
        continue
    ps = [p.strip() for p in params.split(',')][1:]      # without the context
    types = []
    for p in ps:
        p = re.sub(r'\[\d*\]', '*', p)                   # v[3] is a pointer
        p = re.sub(r'(?<![A-Za-z])short alpha', 'GLshort alpha', p)
        t = re.match(r'((?:const\s+)?GL\w+\s*\*?)', p).group(1).strip()
        if '*' in p and '*' not in t:
            t += ' *'
        types.append(re.sub(r'\s*\*', ' *', t))
    slots.append((name[3:], types))

def kind(name):
    if name.startswith('ReplacementCode'):
        return 'none'
    return 'packed' if name.endswith('SUN') else 'plain'

out = []
out.append('''/*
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
''')
names = 'abcdefghijklmnopqrstuvwxyz'
for name, types in slots:
    args = ', '.join('%s%s%s' % (t, '' if t.endswith('*') else ' ', names[i]) for i, t in enumerate(types))
    call = ', '.join(names[i] for i in range(len(types)))
    k = kind(name)
    out.append('static void\nsun_%s(ctx_t x%s%s)\n{\n\t(void)x;' % (name, ', ' if args else '', args))
    if k == 'plain':
        out.append('\tgl%s(%s);' % (name, call))
    elif k == 'none':
        out.append('\t' + ' '.join('(void)%s;' % names[i] for i in range(len(types))))
    else:
        # the parts of a packed vertex, in the order of the name: each takes its count
        parts = re.findall(r'(TexCoord|Color|Normal|Vertex)(\d)(ub|f)', name)
        vec = name.endswith('vSUN')
        at = 0
        for i, (what, n, ty) in enumerate(parts):
            n = int(n)
            if vec:
                out.append('\tgl%s%d%sv(%s);' % (what, n, ty, names[i]))
            else:
                out.append('\tgl%s%d%s(%s);' % (what, n, ty, ', '.join(names[at:at + n])))
                at += n
    out.append('}\n')
out.append('/* 10 more slots that Sun left unused */')
out.append('static void\nsun_unused(ctx_t x)\n{\n\t(void)x;\n}\n')
out.append('static void (*const sun_table[])(void) = {')
for name, types in slots:
    out.append('\t(void (*)(void))sun_%s,' % name)
for i in range(10):
    out.append('\t(void (*)(void))sun_unused,')
out.append('};\n')
out.append('static int sun_context;\n')
out.append('void *sunOglCurPrimTablePtr = (void *)sun_table;')
out.append('void *sunOglCurrentContext = &sun_context;')
print('\n'.join(out))
