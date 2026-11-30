# HakiOS: libOSMesa over Mesa main's state tracker and panfrost (the HakiosMali service), and its test

libosmesa_hakios = shared_library(
  'OSMesa',
  files('hakios_osmesa.c', 'gl_exports.c', 'gl_exports.S'),
  include_directories : [
    inc_include, inc_src, inc_mesa, include_directories('../../../mesa/glapi'), inc_gallium,
    inc_gallium_aux, inc_util, include_directories('../../drivers/panfrost'),
  ],
  c_args : [compile_args_panfrost],
  gnu_symbol_visibility : 'hidden',
  link_with : [libmesa, libgallium, libglapi],
  dependencies : [driver_panfrost, panfrost_deps, idep_nir, idep_mesautil, idep_xmlconfig, dep_libdrm, dep_thread],
  soversion : '8',
  darwin_versions : ['9', '9.0'],
  install : false,
  build_by_default : false,
)

shared_glapi_lib = libosmesa_hakios

hakios_gl_test = executable(
  'hakios_gl_test',
  files('hakios_gl_test.c'),
  link_with : [libosmesa_hakios],
  link_args : ['-framework', 'IOSurface', '-framework', 'CoreFoundation'],
  build_by_default : false,
)
