cmake_minimum_required(VERSION 3.20)
project(nv2a_dk C)

# deko3d renderer for the pushbuffer executor (XBOXRECOMP_DEKO3D=ON, Switch
# only; docs/decisions/0011). Shares the shader generators with nv2a_gl.
add_library(xbox_nv2a_dk STATIC
    nv2a_dk.c
    dk_osd.c
    ../nv2a_gl/gl_vsh.c
    ../nv2a_gl/gl_psh.c
    ../nv2a_gl/hd_pack.c
)
target_include_directories(xbox_nv2a_dk PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# Clip y turned over in the shaders by default (nv2a_dk_glsl.h); the run's
# RECOMP_DK_FLIPY overrides it.
set(DK_FLIPY_DEFAULT 0 CACHE STRING "deko3d: clip y turned over by default (0/1)")
target_compile_definitions(xbox_nv2a_dk PRIVATE DK_FLIPY_DEFAULT=${DK_FLIPY_DEFAULT})
target_link_libraries(xbox_nv2a_dk PUBLIC deko3d nx)
target_compile_options(xbox_nv2a_dk PRIVATE -Wall -Wextra -Wno-unused-parameter
    -Wno-missing-field-initializers -O2
    # A frame-pointer chain for the crash handler's host stack (src/switch_nx.c).
    -fno-omit-frame-pointer)
