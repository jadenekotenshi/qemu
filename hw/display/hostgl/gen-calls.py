#!/usr/bin/env python3
#
# Generate the host side decoder of the hostgl command buffers from
# glapi.json: one function for each OpenGL entry point, which takes the
# arguments out of a command and makes the call on the host's OpenGL.
#
# Ported from IRIS (https://github.com/techomancer/iris),
# Copyright (c) 2026, Dominik Behr.  The licence notice is in service.c.
# glapi.json comes from there and must stay in step with the guest's
# library, which is made from the same description.
#
# SPDX-License-Identifier: GPL-2.0-or-later AND BSD-3-Clause

import json
import re
import sys

SCALARS = {
    'GLenum': 'uint32_t', 'GLbitfield': 'uint32_t', 'GLuint': 'uint32_t',
    'GLint': 'int32_t', 'GLsizei': 'int32_t', 'GLshort': 'int16_t',
    'GLushort': 'uint16_t', 'GLbyte': 'int8_t', 'GLubyte': 'uint8_t',
    'GLboolean': 'uint8_t', 'GLfloat': 'float', 'GLclampf': 'float',
    'GLdouble': 'double', 'GLclampd': 'double',
}
ELEMS = {
    'u8': 'uint8_t', 'i8': 'int8_t', 'u16': 'uint16_t', 'i16': 'int16_t',
    'u32': 'uint32_t', 'i32': 'int32_t', 'f32': 'float', 'f64': 'double',
}
SIZES = {'u8': 1, 'i8': 1, 'u16': 2, 'i16': 2, 'u32': 4, 'i32': 4,
         'f32': 4, 'f64': 8}
ARRAYS = ('inline', 'map')

# The guest's library does these itself and never sends them
GUEST = {'glArrayElement', 'glArrayElementEXT', 'glGetPointerv',
         'glGetPointervEXT', 'glGetString', 'glFlush', 'glFinish'}

# These read the frame buffer: a multisampled one is resolved first
READERS = {'glReadPixels', 'glCopyPixels', 'glCopyTexImage1D',
           'glCopyTexImage2D', 'glCopyTexSubImage1D', 'glCopyTexSubImage2D',
           'glCopyTexSubImage3D', 'glCopyColorTable', 'glCopyColorSubTable',
           'glCopyConvolutionFilter1D', 'glCopyConvolutionFilter2D'}

# The imaging functions: not every host has them
IMAGING = re.compile(r'Color(Sub)?Table|Convolution|Separable|Histogram|Minmax')

# The host's name for a function that has another one there
RENAMED = {
    'glPointParameterfSGIS': 'glPointParameterf',
    'glPointParameterfvSGIS': 'glPointParameterfv',
    'glSampleMaskSGIS': 'glSampleCoverage',
}
VENDOR = re.compile(r'(EXT|SGIX|SGIS|SGI)$')


def host_name(name, names):
    """What the host's OpenGL calls it, or None if it has no such function"""
    if name in RENAMED:
        return RENAMED[name]
    if name.endswith('ARB'):
        return name[:-3]
    core = VENDOR.sub('', name)
    return core if core in names else None


def layout(fn):
    """The offset of each argument in the command"""
    off = 4
    offs = []
    for p in fn['params']:
        if p['ptr'] == 0:
            if SCALARS[p['type']] == 'double':
                off = (off + 7) & ~7
                offs.append(off)
                off += 8
            else:
                offs.append(off)
                off += 4
        elif p.get('kind') in ARRAYS:
            offs.append(off)
            off += 12
        else:
            offs.append(off)
            off += 8
    return offs


def count(expr, local):
    def name(m):
        w = m.group(0)
        return f'(int64_t){local[w]}' if w in local else w
    return re.sub(r'[A-Za-z_]\w*', name, expr)


def need(p, local):
    """How many elements the host's OpenGL reads of an array"""
    if p['kind'] == 'map':
        orders = p['orders']
        guard = ' && '.join(f'{local[o]} > 0' for o, _ in orders)
        terms = ' + '.join(f'((int64_t){local[o]} - 1) * {local[s]}'
                           for o, s in orders)
        comps = f"hostgl_map_components({local[p['target']]})"
        return f'{guard} ? {terms} + {comps} : 0'
    if 'table' in p:
        return f"size_{p['table']}({local[p['key']]})"
    return count(p['count'], local)


def out_count(p, local):
    if 'count' in p:
        return count(p['count'], local)
    if 'table' in p:
        return f"size_{p['table']}({local[p['key']]})"
    if 'get' in p:
        return f"get_count({local[p['get']]})"
    if 'pixelmap' in p:
        return f"x_pixelmap_size(x, {local[p['pixelmap']]})"
    if 'mapquery' in p:
        t, q = p['mapquery']
        return f'x_mapquery_count(x, {local[t]}, {local[q]})'
    return None


def special(name, params, local):
    """Calls that exec.c does itself: a statement, or None"""
    a = [local[p['name']] for p in params]
    base = re.sub(r'(ARB|EXT|SGIX|SGIS|SGI)$', '', name)
    simple = {
        'glAccum': 'x_accum', 'glClearAccum': 'x_clear_accum',
        'glClear': 'x_clear', 'glSelectTextureSGIS': 'x_select_texture',
        'glClientActiveTextureARB': 'x_client_active_texture',
        'glMTexCoord2fSGIS': 'x_mtex_coord2f',
        'glPolygonOffsetEXT': 'x_polygon_offset_ext',
    }
    if name == 'glFlushRasterSGIX':
        return ';'
    if name in simple:
        return f"{simple[name]}(x, {', '.join(a)});"
    if name in ('glPixelStorei', 'glPixelStoref'):
        return f'x_pixel_store(x, {a[0]}, {a[1]});'
    if name in ('glEnableClientState', 'glDisableClientState'):
        on = 'true' if name.startswith('glEnable') else 'false'
        return f'x_client_state(x, {a[0]}, {on});'
    if name in ('glEnable', 'glDisable'):
        on = 'true' if name == 'glEnable' else 'false'
        return f'x_enable(x, {a[0]}, {on});'
    if name in ('glDrawBuffer', 'glReadBuffer'):
        draw = 'true' if name == 'glDrawBuffer' else 'false'
        return f'x_color_buffer(x, {draw}, {a[0]});'
    if name == 'glGetError':
        return '*ret = gl.GetError();'
    if name == 'glIsEnabled':
        return f'*ret = x_is_enabled(x, {a[0]});'
    if name == 'glMTexCoord2fvSGIS':
        return f'x_mtex_coord2f(x, {a[0]}, a1[0], a1[1]);'
    if name == 'glRenderMode':
        return f'*ret = x_render_mode(x, {a[0]});'
    if base == 'glDrawArrays':
        return f'return x_draw_arrays(x, {a[0]}, {a[1]}, {a[2]});'
    if name == 'glDrawElements':
        return f'return x_draw_elements(x, {a[0]}, {a[1]}, {a[2]}, {a[3]});'
    if name == 'glDrawRangeElements':
        return f'return x_draw_elements(x, {a[0]}, {a[3]}, {a[4]}, {a[5]});'
    if name == 'glFeedbackBuffer':
        return f'return x_feedback_buffer(x, {a[0]}, {a[1]}, {a[2]});'
    if name == 'glSelectBuffer':
        return f'return x_select_buffer(x, {a[0]}, {a[1]});'
    if name == 'glInterleavedArrays':
        return f'x_interleaved_arrays(x, {a[0]}, {a[1]}, {a[2]});'
    m = re.match(r'^gl(Vertex|Normal|Color|Index|TexCoord|EdgeFlag)Pointer$',
                 base)
    if m:
        kinds = ['Vertex', 'Normal', 'Color', 'Index', 'TexCoord', 'EdgeFlag']
        size = local.get('size', '3' if m.group(1) == 'Normal' else '1')
        typ = local.get('type', '0x1401')
        return (f"x_array_pointer(x, {kinds.index(m.group(1))}, {size}, "
                f"{typ}, {local['stride']}, {local['pointer']});")
    return None


def gen_call(i, fn, host, out):
    name = fn['name']
    params = fn['params']
    offs = layout(fn)
    local = {p['name']: f'a{k}' for k, p in enumerate(params)}
    decl = []
    code = []
    args = []
    types = []
    formats = set()
    pixtypes = {}

    for p in params:
        if p.get('kind') in ('image', 'outimage') and p.get('format_param'):
            formats.add(p['format_param'])
            if p.get('type_param'):
                pixtypes[p['type_param']] = p['format_param']

    for k, p in enumerate(params):
        off = offs[k]
        if p['ptr'] == 0:
            t = SCALARS[p['type']]
            get = {'double': 'x_f64', 'float': 'x_f32'}.get(t, 'x_i32')
            decl.append(f'{t} a{k} = {get}(x, {off});')
            types.append(t)
            if p['name'] in formats:
                args.append(f'hostgl_format(a{k})')
            elif p['name'] in pixtypes:
                args.append(f'hostgl_type({local[pixtypes[p["name"]]]}, a{k})')
            else:
                args.append(f'a{k}')
            continue
        kind = p.get('kind')
        if kind in ARRAYS:
            if p.get('typed'):
                decl.append(f'const void *a{k};')
                types.append('const void *')
                code.append(f"a{k} = x_array_typed(x, {off}, "
                            f"{local[p['typed']]}, {need(p, local)});")
            else:
                t = ELEMS[p['elem']]
                decl.append(f'const {t} *a{k};')
                types.append(f'const {t} *')
                code.append(f"a{k} = x_array(x, {off}, {need(p, local)}, "
                            f"{SIZES[p['elem']]});")
            code.append(f'if (!a{k}) {{\n        return false;\n    }}')
            args.append(f'a{k}')
            continue
        decl.append(f'uint64_t a{k} = x_addr(x, {off});')
        if kind == 'out':
            e = p.get('elem') if p.get('elem') not in (None, 'void') else 'u8'
            t = ELEMS[e]
            n = out_count(p, local)
            if n is None:
                return False
            decl.append(f'{t} *o{k};')
            code.append(f'o{k} = x_out(x, a{k}, {n}, {SIZES[e]});')
            code.append(f'if (!o{k}) {{\n        return false;\n    }}')
            args.append(f'o{k}')
            types.append(f'{t} *')
        elif kind in ('image', 'outimage'):
            fmt = local.get(p.get('format_param', ''), '0')
            typ = local.get(p.get('type_param', ''), '0')
            decl.append(f'void *p{k};')
            if 'dims' in p:
                dims = [local.get(d, d) for d in p['dims']]
                decl.append(f"int32_t d{k}[] = {{ {', '.join(dims)} }};")
                n = str(len(dims))
            else:
                target = local.get('target', '0')
                level = local.get('level', '0')
                decl.append(f'int32_t d{k}[4];')
                decl.append(f'int n{k};')
                what = re.sub(r'\W', '_', p['dims_from']).upper()
                code.append(f'n{k} = x_dims_from(x, DIMS_{what}, {target}, '
                            f'{level}, d{k});')
                n = f'n{k}'
            bitmap = 'true' if p.get('bitmap') else 'false'
            outp = 'true' if kind == 'outimage' else 'false'
            code.append(f'if (!x_image(x, &p{k}, a{k}, d{k}, {n}, {fmt}, '
                        f'{typ}, {bitmap}, {outp})) {{\n'
                        f'        return false;\n    }}')
            args.append(f'p{k}')
            types.append('const void *' if p['const'] else 'void *')
        else:
            args.append(f'a{k}')
            types.append('uint64_t')

    body = special(name, params, local)
    if not body and not host:
        return False
    if body:
        code.append(body)
    else:
        ret = 'void' if fn['ret'] == 'void' else SCALARS[fn['ret']]
        if name in READERS:
            code.append('x_resolve_read(x);')
        code.append(f'f = x_func(x, {i});')
        code.append('if (!f) {\n        return false;\n    }')
        decl.append(f"{ret} (*f)({', '.join(types) or 'void'});")
        call = f"f({', '.join(args)});"
        kind = {'glGetBooleanv': 'GET_BOOLEAN', 'glGetIntegerv': 'GET_INTEGER',
                'glGetFloatv': 'GET_FLOAT', 'glGetDoublev': 'GET_DOUBLE'}
        if name in kind:
            code.append(f'if (!x_get_ours(x, a0, o1, {kind[name]})) {{\n'
                        f'        {call}\n    }}')
        elif ret == 'void':
            code.append(call)
        else:
            code.append(f'*ret = {call}')
        internal = [k for k, p in enumerate(params) if p['name'] in
                    ('internalformat', 'internalFormat', 'components')]
        if ret == 'void' and internal and 'target' in local and \
                'level' in local:
            code.append(f"x_note_internal(x, {local['target']}, "
                        f"{local['level']}, a{internal[0]});")
        if name == 'glGetTexLevelParameteriv':
            code.append('x_internal_answer(x, a0, a1, a2, o3, NULL);')
        if name == 'glGetTexLevelParameterfv':
            code.append('x_internal_answer(x, a0, a1, a2, NULL, o3);')

    def used(d, others):
        m = re.match(r'\w+ (a\d+) =', d)
        return not m or re.search(rf'\b{m.group(1)}\b', ' '.join(others))

    decl = [d for d in decl if used(d, [o for o in decl if o != d] + code)]
    out.append(f'static bool call_{name}(Exec *x, uint64_t *ret)')
    out.append('{')
    out += ['    ' + d for d in decl]
    if decl:
        out.append('')
    out += ['    ' + c for c in code]
    if not code[-1].startswith('return'):
        out.append('    return true;')
    out.append('}')
    out.append('')
    return True


def main():
    api = json.load(open(sys.argv[1]))
    enums = api['enums']
    out = ['/* Generated by gen-calls.py from glapi.json: do not edit. */', '']

    for table, entries in sorted(api['sizes'].items()):
        if table == 'CallLists':
            continue
        values = {}
        for ename, n in entries.items():
            values.setdefault(enums[ename], n)
        out += [f'static inline int64_t size_{table}(uint32_t pname)', '{',
                '    switch (pname) {']
        for v, n in sorted(values.items()):
            out += [f'    case {v:#x}:', f'        return {n};']
        out += ['    default:', '        return 1;', '    }', '}', '']

    out += ['static int64_t get_count(uint32_t pname)', '{',
            '    switch (pname) {']
    seen = set()
    for ename, n in sorted(api['get_multi'].items(),
                           key=lambda kv: enums[kv[0]]):
        if enums[ename] not in seen:
            seen.add(enums[ename])
            out += [f'    case {enums[ename]:#x}: /* {ename} */',
                    f'        return {n};']
    out += ['    default:', '        return 1;', '    }', '}', '']

    names = {fn['name'] for fn in api['functions']}
    defs = []
    for i, fn in enumerate(api['functions']):
        name = fn['name']
        host = host_name(name, names)
        ok = name not in GUEST and gen_call(i, fn, host, out)
        defs.append(f'    {{ "{name}", ' +
                    (f'call_{name}, ' if ok else 'NULL, ') +
                    (f'"{host}", ' if ok and host else 'NULL, ') +
                    ('true' if IMAGING.search(name) else 'false') + ' },')
    out += ['const HostGLCallDef hostgl_calls[] = {'] + defs
    out += ['};', 'const unsigned hostgl_num_calls = '
            'ARRAY_SIZE(hostgl_calls);']
    open(sys.argv[2], 'w').write('\n'.join(out) + '\n')


if __name__ == '__main__':
    main()
