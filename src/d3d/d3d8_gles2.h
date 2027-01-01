/*
 * d3d8_gles2.h - GLSL ES 1.00 shader emitters and PS4 Piglet GLES2 backend.
 *
 * Targets PlayStation 4 via Sony's libScePigletv2VSH (OpenGL ES 2.0 + EGL)
 * and libSceShaccVSH (runtime GLSL ES -> GCN shader compiler).
 */
#ifndef XBOXRECOMP_D3D8_GLES2_H
#define XBOXRECOMP_D3D8_GLES2_H

#include "d3d8_vsh_parse.h"
#include "d3d8_combiners_parse.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Emit a GLSL ES 1.00 vertex shader for a parsed NV2A vertex program.
 * Returns written byte length, or -1 on buffer overflow. */
int d3d8_vsh_emit_gles2(const NV2AVshProgram *prog, char *buf, int bufsize);

/* Emit a GLSL ES 1.00 fragment shader for a decoded NV2A register combiner
 * state. Returns written byte length, or -1 on buffer overflow. */
int d3d8_combiners_emit_gles2(const NV2ACombinerState *state,
                              char *buf, int bufsize);

/* Register the PS4 Piglet GLES2 pushbuffer backend (default on PS4, or
 * RECOMP_PB_BACKEND=gles2). */
void nv2a_pb_gles2_register_from_env(void);

/* Initialize / shutdown the Piglet EGL + GLES2 context (1920x1080). */
int  nv2a_pb_gles2_init_context(int width, int height);
void nv2a_pb_gles2_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* XBOXRECOMP_D3D8_GLES2_H */
