# deko3d present passes

Fixed shaders of nv2a_dk.c's present (FXAA and sharpening, FSR 1.0's EASU
and RCAS), compiled by uam into the pack with the generated ones. The file
name is the key nv2a_dk.c looks them up by (`DK_POST_*`), the extension the
stage. Written from nv2a_gl.c's present passes (FXAA 3.11 after Lottes, CAS
and FSR 1.0 after AMD's published ffx_fsr1.h, MIT), in Vulkan GLSL.

All of them take one uniform block at binding 0 and the picture at binding 0:

- `u_a`, `u_b`: per pass (see each shader)
- `u_c`: x CAS weight (FXAA pass), y FXAA on, z clip y turned over
