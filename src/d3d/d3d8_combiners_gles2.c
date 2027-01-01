/*
 * d3d8_combiners_gles2.c - NV2A register combiners -> pure inline GLSL ES 1.00
 * fragment shader emitter for PS4 Piglet (libScePigletv2VSH + libSceShaccVSH).
 *
 * All input mappings, output ops, and final mappings are constant-folded in C
 * (zero GLSL helper functions, zero int parameters, zero unused samplers) so
 * libSceShaccVSH compiles every fragment shader instantaneously without crashing.
 */
#include "d3d8_gles2.h"
#include <stdio.h>
#include <string.h>

#define EMIT(fmt, ...) do { \
    int _n = snprintf(buf + off, (size_t)(bufsize - off), fmt, ##__VA_ARGS__); \
    if (_n < 0 || off + _n >= bufsize) return -1; \
    off += _n; \
} while (0)

static void input_src(const NV2ACombinerInput *in, int alpha_portion,
                      char *out, size_t n)
{
    int reg = (int)in->reg & 0xF;
    if (alpha_portion)
        snprintf(out, n, "x%d.%s", reg, in->alpha_rep ? "a" : "b");
    else
        snprintf(out, n, "x%d.%s", reg, in->alpha_rep ? "aaa" : "rgb");
}

static void emit_map_expr(char *out, size_t n, const char *src, int m, int is_vec3)
{
    const char *z = is_vec3 ? "vec3(0.0)" : "0.0";
    const char *o = is_vec3 ? "vec3(1.0)" : "1.0";
    const char *h = is_vec3 ? "vec3(0.5)" : "0.5";
    const char *t = is_vec3 ? "vec3(2.0)" : "2.0";
    switch (m & 7) {
    case 0: snprintf(out, n, "max(%s, %s)", src, z); break;
    case 1: snprintf(out, n, "(%s - clamp(%s, %s, %s))", o, src, z, o); break;
    case 2: snprintf(out, n, "(%s * max(%s, %s) - %s)", t, src, z, o); break;
    case 3: snprintf(out, n, "(%s - %s * max(%s, %s))", o, t, src, z); break;
    case 4: snprintf(out, n, "(max(%s, %s) - %s)", src, z, h); break;
    case 5: snprintf(out, n, "(%s - max(%s, %s))", h, src, z); break;
    case 6: snprintf(out, n, "(%s)", src); break;
    default: snprintf(out, n, "(-(%s))", src); break;
    }
}

static void emit_op_expr(char *out, size_t n, const char *expr, int op, int is_vec3)
{
    const char *neg1 = is_vec3 ? "vec3(-1.0)" : "-1.0";
    const char *pos1 = is_vec3 ? "vec3(1.0)"  : "1.0";
    switch (op & 7) {
    case 1: snprintf(out, n, "clamp((%s) - %s, %s, %s)", expr, is_vec3 ? "vec3(0.5)" : "0.5", neg1, pos1); break;
    case 2: snprintf(out, n, "clamp((%s) * 2.0, %s, %s)", expr, neg1, pos1); break;
    case 3: snprintf(out, n, "clamp(((%s) - %s) * 2.0, %s, %s)", expr, is_vec3 ? "vec3(0.5)" : "0.5", neg1, pos1); break;
    case 4: snprintf(out, n, "clamp((%s) * 4.0, %s, %s)", expr, neg1, pos1); break;
    case 6: snprintf(out, n, "clamp((%s) * 0.5, %s, %s)", expr, neg1, pos1); break;
    default: snprintf(out, n, "clamp(%s, %s, %s)", expr, neg1, pos1); break;
    }
}

static void emit_fmap_expr(char *out, size_t n, const char *src, int inv, int is_vec3)
{
    const char *z = is_vec3 ? "vec3(0.0)" : "0.0";
    const char *o = is_vec3 ? "vec3(1.0)" : "1.0";
    if (inv & 1)
        snprintf(out, n, "(%s - clamp(%s, %s, %s))", o, src, z, o);
    else
        snprintf(out, n, "clamp(%s, %s, %s)", src, z, o);
}

int d3d8_combiners_emit_gles2(const NV2ACombinerState *state,
                              char *buf, int bufsize)
{
    int off = 0;
    int s, t;

    EMIT("precision highp float;\n"
         "varying vec4 v_d0;\n"
         "varying vec4 v_d1;\n"
         "varying vec4 v_t0;\n"
         "varying vec4 v_t1;\n"
         "varying vec4 v_t2;\n"
         "varying vec4 v_t3;\n"
         "varying float v_fog;\n");

    /* Only declare texture samplers that are actually referenced */
    for (t = 0; t < NV2A_MAX_TEXTURES; t++) {
        NV2ATextureMode mode = state->tex_mode[t];
        if (mode == NV2A_TEXMODE_CUBEMAP) {
            EMIT("uniform samplerCube u_cube%d;\n", t);
        } else if (mode != NV2A_TEXMODE_NONE && mode != NV2A_TEXMODE_PASSTHRU &&
                   mode != NV2A_TEXMODE_CLIPPLANE) {
            EMIT("uniform sampler2D u_tex%d;\n", t);
        }
    }

    EMIT("uniform vec4 u_rc_c0[8];\n"
         "uniform vec4 u_rc_c1[8];\n"
         "uniform vec4 u_rc_sf0;\n"
         "uniform vec4 u_rc_sf1;\n"
         "uniform vec4 u_fog_color;\n"
         "uniform vec4 u_atest;\n"
         "void main() {\n"
         "    vec4 x0 = vec4(0.0);\n"
         "    vec4 x1 = vec4(0.0);\n"
         "    vec4 x2 = vec4(0.0);\n"
         "    vec4 x3 = vec4(u_fog_color.rgb, %s);\n"
         "    vec4 x4 = v_d0;\n"
         "    vec4 x5 = v_d1;\n"
         "    vec4 x6 = vec4(0.0);\n"
         "    vec4 x7 = vec4(0.0);\n"
         "    vec4 x8 = vec4(0.0, 0.0, 0.0, 1.0);\n"
         "    vec4 x9 = vec4(0.0, 0.0, 0.0, 1.0);\n"
         "    vec4 x10 = vec4(0.0, 0.0, 0.0, 1.0);\n"
         "    vec4 x11 = vec4(0.0, 0.0, 0.0, 1.0);\n"
         "    vec4 x12 = vec4(0.0);\n"
         "    vec4 x13 = vec4(0.0);\n",
         state->fog_input ? "clamp(v_fog, 0.0, 1.0)" : "u_fog_color.a");

    /* Texture stages 0..3 -> x8..x11 */
    for (t = 0; t < NV2A_MAX_TEXTURES; t++) {
        NV2ATextureMode mode = state->tex_mode[t];
        int reg = 8 + t;
        if (mode == NV2A_TEXMODE_NONE) {
            continue;
        } else if (mode == NV2A_TEXMODE_PASSTHRU) {
            EMIT("    x%d = clamp(v_t%d, 0.0, 1.0);\n", reg, t);
        } else if (mode == NV2A_TEXMODE_CLIPPLANE) {
            uint8_t cm = state->clip_mode[t];
            EMIT("    x%d = vec4(0.0);\n", reg);
            EMIT("    if ((v_t%d.x %s 0.0) || (v_t%d.y %s 0.0) || (v_t%d.z %s 0.0) || (v_t%d.w %s 0.0)) discard;\n",
                 t, (cm & 1) ? ">=" : "<",
                 t, (cm & 2) ? ">=" : "<",
                 t, (cm & 4) ? ">=" : "<",
                 t, (cm & 8) ? ">=" : "<");
        } else if (mode == NV2A_TEXMODE_CUBEMAP) {
            EMIT("    x%d = textureCube(u_cube%d, v_t%d.xyz);\n", reg, t, t);
        } else {
            EMIT("    { float _q%d = (abs(v_t%d.w) > 1e-6) ? v_t%d.w : 1.0; "
                 "x%d = texture2D(u_tex%d, v_t%d.xy / _q%d); }\n",
                 t, t, t, reg, t, t, t);
        }
        if (state->alpha_kill & (1u << t)) {
            EMIT("    if (x%d.a < 0.00196) discard;\n", reg);
        }
    }

    /* General combiner stages 0..num_stages-1 */
    int nstages = state->num_stages;
    if (nstages < 0) nstages = 0;
    if (nstages > NV2A_MAX_COMBINER_STAGES) nstages = NV2A_MAX_COMBINER_STAGES;

    for (s = 0; s < nstages; s++) {
        const NV2ACombinerStage *st = &state->stages[s];
        char rA[24], rB[24], rC[24], rD[24];
        char aA[24], aB[24], aC[24], aD[24];
        char mRA[96], mRB[96], mRC[96], mRD[96];
        char mAA[96], mAB[96], mAC[96], mAD[96];
        char opExpr[128];
        int c0_idx = state->uniq_c0 ? s : 0;
        int c1_idx = state->uniq_c1 ? s : 0;

        EMIT("    x1 = u_rc_c0[%d]; x2 = u_rc_c1[%d];\n", c0_idx, c1_idx);

        input_src(&st->rgb_input[0], 0, rA, sizeof(rA));
        input_src(&st->rgb_input[1], 0, rB, sizeof(rB));
        input_src(&st->rgb_input[2], 0, rC, sizeof(rC));
        input_src(&st->rgb_input[3], 0, rD, sizeof(rD));
        input_src(&st->alpha_input[0], 1, aA, sizeof(aA));
        input_src(&st->alpha_input[1], 1, aB, sizeof(aB));
        input_src(&st->alpha_input[2], 1, aC, sizeof(aC));
        input_src(&st->alpha_input[3], 1, aD, sizeof(aD));

        emit_map_expr(mRA, sizeof(mRA), rA, st->rgb_input[0].mapping, 1);
        emit_map_expr(mRB, sizeof(mRB), rB, st->rgb_input[1].mapping, 1);
        emit_map_expr(mRC, sizeof(mRC), rC, st->rgb_input[2].mapping, 1);
        emit_map_expr(mRD, sizeof(mRD), rD, st->rgb_input[3].mapping, 1);
        emit_map_expr(mAA, sizeof(mAA), aA, st->alpha_input[0].mapping, 0);
        emit_map_expr(mAB, sizeof(mAB), aB, st->alpha_input[1].mapping, 0);
        emit_map_expr(mAC, sizeof(mAC), aC, st->alpha_input[2].mapping, 0);
        emit_map_expr(mAD, sizeof(mAD), aD, st->alpha_input[3].mapping, 0);

        EMIT("    {\n"
             "        vec3 _rA = %s;\n"
             "        vec3 _rB = %s;\n"
             "        vec3 _rC = %s;\n"
             "        vec3 _rD = %s;\n"
             "        float _aA = %s;\n"
             "        float _aB = %s;\n"
             "        float _aC = %s;\n"
             "        float _aD = %s;\n",
             mRA, mRB, mRC, mRD, mAA, mAB, mAC, mAD);

        emit_op_expr(opExpr, sizeof(opExpr),
                     st->rgb_output.ab_dot ? "vec3(dot(_rA, _rB))" : "_rA * _rB",
                     st->rgb_output.output_map, 1);
        EMIT("        vec3 _rAB = %s;\n", opExpr);

        emit_op_expr(opExpr, sizeof(opExpr),
                     st->rgb_output.cd_dot ? "vec3(dot(_rC, _rD))" : "_rC * _rD",
                     st->rgb_output.output_map, 1);
        EMIT("        vec3 _rCD = %s;\n", opExpr);

        emit_op_expr(opExpr, sizeof(opExpr),
                     st->rgb_output.mux_sum ? "((x12.a >= 0.5) ? _rCD : _rAB)" : "_rAB + _rCD",
                     st->rgb_output.output_map, 1);
        EMIT("        vec3 _rSUM = %s;\n", opExpr);

        emit_op_expr(opExpr, sizeof(opExpr), "_aA * _aB", st->alpha_output.output_map, 0);
        EMIT("        float _aAB = %s;\n", opExpr);

        emit_op_expr(opExpr, sizeof(opExpr), "_aC * _aD", st->alpha_output.output_map, 0);
        EMIT("        float _aCD = %s;\n", opExpr);

        emit_op_expr(opExpr, sizeof(opExpr),
                     st->alpha_output.mux_sum ? "((x12.a >= 0.5) ? _aCD : _aAB)" : "_aAB + _aCD",
                     st->alpha_output.output_map, 0);
        EMIT("        float _aSUM = %s;\n", opExpr);

        if (st->rgb_output.ab_dst >= NV2A_REG_V0 && st->rgb_output.ab_dst <= NV2A_REG_R1) {
            EMIT("        x%d.rgb = _rAB;\n", (int)st->rgb_output.ab_dst);
            if (st->rgb_output.ab_blue_to_alpha)
                EMIT("        x%d.a = _rAB.b;\n", (int)st->rgb_output.ab_dst);
        }
        if (st->rgb_output.cd_dst >= NV2A_REG_V0 && st->rgb_output.cd_dst <= NV2A_REG_R1) {
            EMIT("        x%d.rgb = _rCD;\n", (int)st->rgb_output.cd_dst);
            if (st->rgb_output.cd_blue_to_alpha)
                EMIT("        x%d.a = _rCD.b;\n", (int)st->rgb_output.cd_dst);
        }
        if (st->rgb_output.sum_dst >= NV2A_REG_V0 && st->rgb_output.sum_dst <= NV2A_REG_R1) {
            EMIT("        x%d.rgb = _rSUM;\n", (int)st->rgb_output.sum_dst);
        }
        if (st->alpha_output.ab_dst >= NV2A_REG_V0 && st->alpha_output.ab_dst <= NV2A_REG_R1)
            EMIT("        x%d.a = _aAB;\n", (int)st->alpha_output.ab_dst);
        if (st->alpha_output.cd_dst >= NV2A_REG_V0 && st->alpha_output.cd_dst <= NV2A_REG_R1)
            EMIT("        x%d.a = _aCD;\n", (int)st->alpha_output.cd_dst);
        if (st->alpha_output.sum_dst >= NV2A_REG_V0 && st->alpha_output.sum_dst <= NV2A_REG_R1)
            EMIT("        x%d.a = _aSUM;\n", (int)st->alpha_output.sum_dst);

        EMIT("    }\n");
    }

    /* Final combiner */
    {
        char fA[24], fB[24], fC[24], fD[24], fE[24], fF[24], fG[24];
        char mE[96], mF[96], mA[96], mB[96], mC[96], mD[96], mG[96];
        EMIT("    x1 = u_rc_sf0; x2 = u_rc_sf1;\n");
        EMIT("    vec4 _v1 = %s;\n", (state->final_flags & 0x20) ? "(vec4(1.0) - clamp(x5, 0.0, 1.0))" : "clamp(x5, 0.0, 1.0)");
        EMIT("    vec4 _r0 = %s;\n", (state->final_flags & 0x40) ? "(vec4(1.0) - clamp(x12, 0.0, 1.0))" : "clamp(x12, 0.0, 1.0)");
        EMIT("    vec4 x14 = %s;\n", (state->final_flags & 0x80) ? "clamp(_v1 + _r0, 0.0, 1.0)" : "(_v1 + _r0)");

        input_src(&state->final_input[4], 0, fE, sizeof(fE));
        input_src(&state->final_input[5], 0, fF, sizeof(fF));
        emit_fmap_expr(mE, sizeof(mE), fE, state->final_input[4].mapping, 1);
        emit_fmap_expr(mF, sizeof(mF), fF, state->final_input[5].mapping, 1);
        EMIT("    vec4 x15 = vec4(%s * %s, 1.0);\n", mE, mF);

        input_src(&state->final_input[0], 0, fA, sizeof(fA));
        input_src(&state->final_input[1], 0, fB, sizeof(fB));
        input_src(&state->final_input[2], 0, fC, sizeof(fC));
        input_src(&state->final_input[3], 0, fD, sizeof(fD));
        input_src(&state->final_input[6], 1, fG, sizeof(fG));
        emit_fmap_expr(mA, sizeof(mA), fA, state->final_input[0].mapping, 1);
        emit_fmap_expr(mB, sizeof(mB), fB, state->final_input[1].mapping, 1);
        emit_fmap_expr(mC, sizeof(mC), fC, state->final_input[2].mapping, 1);
        emit_fmap_expr(mD, sizeof(mD), fD, state->final_input[3].mapping, 1);
        emit_fmap_expr(mG, sizeof(mG), fG, state->final_input[6].mapping, 0);

        EMIT("    vec3 _fA = %s;\n"
             "    vec3 _fB = %s;\n"
             "    vec3 _fC = %s;\n"
             "    vec3 _fD = %s;\n"
             "    float _fG = %s;\n"
             "    vec4 _out = vec4(clamp(_fA * _fB + (vec3(1.0) - _fA) * _fC + _fD, 0.0, 1.0), clamp(_fG, 0.0, 1.0));\n",
             mA, mB, mC, mD, mG);
    }

    /* Alpha test using pure float comparisons (no int casts for ShaccVSH) */
    EMIT("    if (u_atest.x > 0.5) {\n"
         "        float _af = u_atest.y;\n"
         "        float _ar = u_atest.z;\n"
         "        bool _pass = true;\n"
         "        if (_af < 0.5) _pass = false;\n"
         "        else if (_af < 1.5) _pass = (_out.a < _ar);\n"
         "        else if (_af < 2.5) _pass = (abs(_out.a - _ar) < 0.00196);\n"
         "        else if (_af < 3.5) _pass = (_out.a <= _ar + 0.00098);\n"
         "        else if (_af < 4.5) _pass = (_out.a > _ar);\n"
         "        else if (_af < 5.5) _pass = (abs(_out.a - _ar) >= 0.00196);\n"
         "        else if (_af < 6.5) _pass = (_out.a >= _ar - 0.00098);\n"
         "        if (!_pass) discard;\n"
         "    }\n"
         "    gl_FragColor = _out;\n"
         "}\n");

    return off;
}
