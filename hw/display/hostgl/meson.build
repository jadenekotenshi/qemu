hostgl_calls = custom_target('hostgl calls.c.inc',
                             input: files('gen-calls.py', 'glapi.json'),
                             output: 'calls.c.inc',
                             command: [python, '@INPUT0@', '@INPUT1@', '@OUTPUT@'])

hostgl_ss = ss.source_set()
hostgl_ss.add(files('service.c', 'exec.c', 'draw.c'), hostgl_calls)
if host_os == 'darwin'
  hostgl_ss.add(files('cgl.c'),
                dependency('appleframeworks', modules: ['CoreFoundation', 'IOSurface']))
elif host_os == 'windows'
  hostgl_ss.add(files('none.c'))
else
  hostgl_ss.add(files('egl.c'))
endif
system_ss.add_all(when: 'CONFIG_HOSTGL', if_true: hostgl_ss)
