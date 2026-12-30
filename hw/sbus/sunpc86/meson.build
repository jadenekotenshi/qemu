# 86Box's 386/486 interpreter. The files in 86box/ are unchanged and have
# warnings that QEMU does not allow.
sunpc86 = static_library('sunpc86',
  files(
    'glue.c',
    'fpu.c',
    'stubs.c',
    '86box/cpu/386.c',
    '86box/cpu/386_common.c',
    '86box/cpu/x86.c',
    '86box/cpu/x86seg.c',
    '86box/cpu/x86seg_2386.c',
    '86box/cpu/x86seg_common.c',
    '86box/cpu/x87.c',
    '86box/cpu/x87_ferr.c',
    '86box/cpu/x87_timings.c',
    '86box/mem/mmu_2386.c',
  ),
  c_args: ['-w', '-fno-strict-aliasing', '-include',
           meson.current_source_dir() / 'prefix.h'],
  include_directories: include_directories('86box/include', '86box/cpu',
                                           '86box/cpu/softfloat3e'),
  implicit_include_directories: true,
  build_by_default: false)
sunpc86_dep = declare_dependency(objects: sunpc86.extract_all_objects(recursive: false))
