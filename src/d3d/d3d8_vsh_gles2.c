/*
 * d3d8_vsh_gles2.c - NV2A vertex program -> GLSL ES 1.00 emitter for PS4 Piglet.
 *
 * Consumes NV2AVshProgram from d3d8_vsh_parse.c and generates strict GLSL ES
 * 1.00 compatible with libScePigletv2VSH + libSceShaccVSH.
 */
#include "d3d8_gles2.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    char *buf;
    int   pos;
    int   size;
    int   overflow;
} StrBuf;

static void sb_init(StrBuf *sb, char *buf, int size)
{
    sb->buf = buf;
    sb->pos = 0;
    sb->size = size;
    sb->overflow = 0;
    if (size > 0)
        buf[0] = '\0';
}

static void sb_append(StrBuf *sb, const char *fmt, ...)
{
    va_list ap;
    int rem, n;
    if (sb->overflow || sb->pos >= sb->size - 1) {
        sb->overflow = 1;
        return;
    }
    rem = sb->size - sb->pos;
    va_start(ap, fmt);
    n = vsnprintf(sb->buf + sb->pos, (size_t)rem, fmt, ap);
    va_end(ap);
    if (n >= 0 && n < rem)
        sb->pos += n;
    else
        sb->overflow = 1;
}

static const char g_comp[] = "xyzw";

static void emit_swizzle(StrBuf *sb, const NV2AVshSwizzle *s)
{
    if (s->x == 0 && s->y == 1 && s->z == 2 && s->w == 3)
        return;
    sb_append(sb, ".%c%c%c%c", g_comp[s->x & 3], g_comp[s->y & 3],
              g_comp[s->z & 3], g_comp[s->w & 3]);
}

static void emit_source(StrBuf *sb, const NV2AVshSrcOperand *src, int scalar)
{
    if (src->negate)
        sb_append(sb, "(-");
    switch (src->reg_type) {
    case NV2A_VSH_REG_TEMP:
        sb_append(sb, "R%d", src->reg_index & 0xF);
        break;
    case NV2A_VSH_REG_INPUT:
        sb_append(sb, "a%d", src->reg_index & 0xF);
        break;
    case NV2A_VSH_REG_CONST:
        if (src->rel_addr) {
            sb_append(sb, "u_c[int(clamp(float(addr0 + %d), 0.0, 191.0))]",
                      src->reg_index);
        } else {
            int idx = src->reg_index;
            if (idx < 0) idx = 0;
            if (idx >= NV2A_VS_MAX_CONSTANTS) idx = NV2A_VS_MAX_CONSTANTS - 1;
            sb_append(sb, "u_c[%d]", idx);
        }
        break;
    default:
        sb_append(sb, "vec4(0.0)");
        break;
    }
    if (scalar) {
        sb_append(sb, ".%c", g_comp[src->swizzle.x & 3]);
    } else {
        emit_swizzle(sb, &src->swizzle);
    }
    if (src->negate)
        sb_append(sb, ")");
}

static void emit_mask(StrBuf *sb, uint8_t mask)
{
    if ((mask & 0xF) == 0xF)
        return;
    sb_append(sb, ".");
    if (mask & 8) sb_append(sb, "x");
    if (mask & 4) sb_append(sb, "y");
    if (mask & 2) sb_append(sb, "z");
    if (mask & 1) sb_append(sb, "w");
}

static void emit_val_masked(StrBuf *sb, const char *var, uint8_t mask)
{
    sb_append(sb, "%s", var);
    emit_mask(sb, mask);
}

static const char *out_reg_name(NV2AVshOutputReg out)
{
    switch (out) {
    case NV2A_VSH_OUT_POS: return "oPos";
    case NV2A_VSH_OUT_D0:  return "oD0";
    case NV2A_VSH_OUT_D1:  return "oD1";
    case NV2A_VSH_OUT_FOG: return "oFog";
    case NV2A_VSH_OUT_PTS: return "oPts";
    case NV2A_VSH_OUT_B0:  return "oB0";
    case NV2A_VSH_OUT_B1:  return "oB1";
    case NV2A_VSH_OUT_T0:  return "oT0";
    case NV2A_VSH_OUT_T1:  return "oT1";
    case NV2A_VSH_OUT_T2:  return "oT2";
    case NV2A_VSH_OUT_T3:  return "oT3";
    default: return NULL;
    }
}

static void emit_store(StrBuf *sb, const NV2AVshDstOperand *dst, const char *val)
{
    if (dst->temp_reg >= 0 && dst->temp_reg < NV2A_VS_MAX_TEMPS && (dst->write_mask & 0xF)) {
        sb_append(sb, "    R%d", dst->temp_reg);
        emit_mask(sb, dst->write_mask);
        sb_append(sb, " = ");
        emit_val_masked(sb, val, dst->write_mask);
        sb_append(sb, ";\n");
        if (dst->temp_reg == 12) {
            sb_append(sb, "    oPos");
            emit_mask(sb, dst->write_mask);
            sb_append(sb, " = ");
            emit_val_masked(sb, val, dst->write_mask);
            sb_append(sb, ";\n");
        }
    }
    if (dst->output_reg != NV2A_VSH_OUT_NONE && (dst->out_mask & 0xF)) {
        const char *oname = out_reg_name(dst->output_reg);
        if (oname) {
            sb_append(sb, "    %s", oname);
            emit_mask(sb, dst->out_mask);
            sb_append(sb, " = ");
            emit_val_masked(sb, val, dst->out_mask);
            sb_append(sb, ";\n");
            if (dst->output_reg == NV2A_VSH_OUT_POS) {
                sb_append(sb, "    R12");
                emit_mask(sb, dst->out_mask);
                sb_append(sb, " = ");
                emit_val_masked(sb, val, dst->out_mask);
                sb_append(sb, ";\n");
            }
        }
    }
}

int d3d8_vsh_emit_gles2(const NV2AVshProgram *prog, char *buf, int bufsize)
{
    StrBuf sb;
    int i;

    sb_init(&sb, buf, bufsize);
    sb_append(&sb,
        "precision highp float;\n"
        "uniform vec4 u_c[192];\n"
        "uniform vec4 u_vp_scale;\n"
        "uniform vec4 u_vp_off;\n"
        "uniform vec2 u_inv_fb;\n"
        "uniform vec4 u_fog_param;\n"
        "uniform float u_fog_mode;\n"
        "uniform float u_fog_gen;\n"
    );

    for (i = 0; i < NV2A_VS_MAX_INPUTS; i++) {
        if (prog->inputs_read & (1u << i))
            sb_append(&sb, "attribute vec4 a%d;\n", i);
    }

    sb_append(&sb,
        "varying vec4 v_d0;\n"
        "varying vec4 v_d1;\n"
        "varying vec4 v_t0;\n"
        "varying vec4 v_t1;\n"
        "varying vec4 v_t2;\n"
        "varying vec4 v_t3;\n"
        "varying float v_fog;\n"
        "vec4 nv_lit(vec4 s) {\n"
        "    float p = clamp(s.w, -128.0, 128.0);\n"
        "    float d = max(s.x, 0.0);\n"
        "    float sp = (s.x > 0.0 && s.y > 0.0) ? pow(s.y, p) : 0.0;\n"
        "    return vec4(1.0, d, sp, 1.0);\n"
        "}\n"
        "void main() {\n"
        "    vec4 R0 = vec4(0.0); vec4 R1 = vec4(0.0); vec4 R2 = vec4(0.0); vec4 R3 = vec4(0.0);\n"
        "    vec4 R4 = vec4(0.0); vec4 R5 = vec4(0.0); vec4 R6 = vec4(0.0); vec4 R7 = vec4(0.0);\n"
        "    vec4 R8 = vec4(0.0); vec4 R9 = vec4(0.0); vec4 R10 = vec4(0.0); vec4 R11 = vec4(0.0);\n"
        "    vec4 R12 = vec4(0.0, 0.0, 0.0, 1.0);\n"
        "    vec4 oPos = vec4(0.0, 0.0, 0.0, 1.0);\n"
        "    vec4 oD0 = vec4(1.0); vec4 oD1 = vec4(0.0);\n"
        "    vec4 oB0 = vec4(1.0); vec4 oB1 = vec4(0.0);\n"
        "    vec4 oFog = vec4(1.0); vec4 oPts = vec4(1.0);\n"
        "    vec4 oT0 = vec4(0.0, 0.0, 0.0, 1.0); vec4 oT1 = vec4(0.0, 0.0, 0.0, 1.0);\n"
        "    vec4 oT2 = vec4(0.0, 0.0, 0.0, 1.0); vec4 oT3 = vec4(0.0, 0.0, 0.0, 1.0);\n"
        "    int addr0 = 0;\n"
        "    vec4 mt = vec4(0.0); vec4 it = vec4(0.0);\n"
    );

    for (i = 0; i < prog->length; i++) {
        const NV2AVshInstruction *in = &prog->insns[i];
        int has_mac = (in->mac_op != NV2A_VSH_MAC_NOP);
        int has_ilu = (in->ilu_op != NV2A_VSH_ILU_NOP);

        if (has_mac) {
            switch (in->mac_op) {
            case NV2A_VSH_MAC_MOV:
                sb_append(&sb, "    mt = ");
                emit_source(&sb, &in->mac_src[0], 0);
                sb_append(&sb, ";\n");
                break;
            case NV2A_VSH_MAC_MUL:
                sb_append(&sb, "    mt = ");
                emit_source(&sb, &in->mac_src[0], 0);
                sb_append(&sb, " * ");
                emit_source(&sb, &in->mac_src[1], 0);
                sb_append(&sb, ";\n");
                break;
            case NV2A_VSH_MAC_ADD:
                sb_append(&sb, "    mt = ");
                emit_source(&sb, &in->mac_src[0], 0);
                sb_append(&sb, " + ");
                emit_source(&sb, &in->mac_src[2], 0);
                sb_append(&sb, ";\n");
                break;
            case NV2A_VSH_MAC_MAD:
                sb_append(&sb, "    mt = ");
                emit_source(&sb, &in->mac_src[0], 0);
                sb_append(&sb, " * ");
                emit_source(&sb, &in->mac_src[1], 0);
                sb_append(&sb, " + ");
                emit_source(&sb, &in->mac_src[2], 0);
                sb_append(&sb, ";\n");
                break;
            case NV2A_VSH_MAC_DP3:
                sb_append(&sb, "    mt = vec4(dot((");
                emit_source(&sb, &in->mac_src[0], 0);
                sb_append(&sb, ").xyz, (");
                emit_source(&sb, &in->mac_src[1], 0);
                sb_append(&sb, ").xyz));\n");
                break;
            case NV2A_VSH_MAC_DPH:
                sb_append(&sb, "    { vec4 _b = ");
                emit_source(&sb, &in->mac_src[1], 0);
                sb_append(&sb, "; mt = vec4(dot((");
                emit_source(&sb, &in->mac_src[0], 0);
                sb_append(&sb, ").xyz, _b.xyz) + _b.w); }\n");
                break;
            case NV2A_VSH_MAC_DP4:
                sb_append(&sb, "    mt = vec4(dot(");
                emit_source(&sb, &in->mac_src[0], 0);
                sb_append(&sb, ", ");
                emit_source(&sb, &in->mac_src[1], 0);
                sb_append(&sb, "));\n");
                break;
            case NV2A_VSH_MAC_DST:
                sb_append(&sb, "    { vec4 _a = ");
                emit_source(&sb, &in->mac_src[0], 0);
                sb_append(&sb, "; vec4 _b = ");
                emit_source(&sb, &in->mac_src[1], 0);
                sb_append(&sb, "; mt = vec4(1.0, _a.y * _b.y, _a.z, _b.w); }\n");
                break;
            case NV2A_VSH_MAC_MIN:
                sb_append(&sb, "    mt = min(");
                emit_source(&sb, &in->mac_src[0], 0);
                sb_append(&sb, ", ");
                emit_source(&sb, &in->mac_src[1], 0);
                sb_append(&sb, ");\n");
                break;
            case NV2A_VSH_MAC_MAX:
                sb_append(&sb, "    mt = max(");
                emit_source(&sb, &in->mac_src[0], 0);
                sb_append(&sb, ", ");
                emit_source(&sb, &in->mac_src[1], 0);
                sb_append(&sb, ");\n");
                break;
            case NV2A_VSH_MAC_SLT:
                sb_append(&sb, "    mt = vec4(lessThan(");
                emit_source(&sb, &in->mac_src[0], 0);
                sb_append(&sb, ", ");
                emit_source(&sb, &in->mac_src[1], 0);
                sb_append(&sb, "));\n");
                break;
            case NV2A_VSH_MAC_SGE:
                sb_append(&sb, "    mt = vec4(greaterThanEqual(");
                emit_source(&sb, &in->mac_src[0], 0);
                sb_append(&sb, ", ");
                emit_source(&sb, &in->mac_src[1], 0);
                sb_append(&sb, "));\n");
                break;
            case NV2A_VSH_MAC_ARL:
                sb_append(&sb, "    addr0 = int(floor(");
                emit_source(&sb, &in->mac_src[0], 1);
                sb_append(&sb, "));\n");
                has_mac = 0;
                break;
            default:
                has_mac = 0;
                break;
            }
        }

        if (has_ilu) {
            switch (in->ilu_op) {
            case NV2A_VSH_ILU_MOV:
                sb_append(&sb, "    it = ");
                emit_source(&sb, &in->ilu_src, 0);
                sb_append(&sb, ";\n");
                break;
            case NV2A_VSH_ILU_RCP:
            case NV2A_VSH_ILU_RCC:
                sb_append(&sb, "    { float _s = ");
                emit_source(&sb, &in->ilu_src, 1);
                sb_append(&sb, "; it = vec4(abs(_s) > 1e-30 ? (1.0 / _s) : 0.0); }\n");
                break;
            case NV2A_VSH_ILU_RSQ:
                sb_append(&sb, "    { float _s = abs(");
                emit_source(&sb, &in->ilu_src, 1);
                sb_append(&sb, "); it = vec4(_s > 1e-30 ? inversesqrt(_s) : 0.0); }\n");
                break;
            case NV2A_VSH_ILU_EXP:
                sb_append(&sb, "    { float _s = ");
                emit_source(&sb, &in->ilu_src, 1);
                sb_append(&sb, "; float _fl = floor(_s); it = vec4(exp2(_fl), _s - _fl, exp2(_s), 1.0); }\n");
                break;
            case NV2A_VSH_ILU_LOG:
                sb_append(&sb, "    { float _s = max(abs(");
                emit_source(&sb, &in->ilu_src, 1);
                sb_append(&sb, "), 1e-30); float _lg = log2(_s); float _fl = floor(_lg); "
                               "it = vec4(_fl, _s / exp2(_fl), _lg, 1.0); }\n");
                break;
            case NV2A_VSH_ILU_LIT:
                sb_append(&sb, "    it = nv_lit(");
                emit_source(&sb, &in->ilu_src, 0);
                sb_append(&sb, ");\n");
                break;
            default:
                has_ilu = 0;
                break;
            }
        }

        if (has_mac)
            emit_store(&sb, &in->mac_dst, "mt");
        if (has_ilu)
            emit_store(&sb, &in->ilu_dst, "it");
    }

    /* NV2A vertex programs output oPos.xy already in surface pixels (0..w, 0..h)
     * and oPos.z in [0..16777215], with oPos.w holding the perspective w.
     * Convert directly to GLES2 clip space (NDC * w) so perspective-correct
     * interpolation matches Metal/Vulkan (d3d8_vsh_glsl.c). */
    sb_append(&sb,
        "    float _w = (oPos.w == 0.0) ? 1.0 : oPos.w;\n"
        "    float _ndc_x = oPos.x * u_inv_fb.x * 2.0 - 1.0;\n"
        "    float _ndc_y = 1.0 - oPos.y * u_inv_fb.y * 2.0;\n"
        "    float _ndc_z = clamp(oPos.z / 16777215.0, 0.0, 1.0) * 2.0 - 1.0;\n"
        "    gl_Position = vec4(_ndc_x * _w, _ndc_y * _w, _ndc_z * _w, _w);\n"
        "    v_d0 = clamp(oD0, 0.0, 1.0);\n"
        "    v_d1 = clamp(oD1, 0.0, 1.0);\n"
        "    v_t0 = oT0; v_t1 = oT1; v_t2 = oT2; v_t3 = oT3;\n"
        "    float _fe = oFog.x;\n"
        "    if (u_fog_mode > 0.5) {\n"
        "        float _fc = u_fog_param.x + _fe * u_fog_param.y + _fe * _fe * u_fog_param.z;\n"
        "        v_fog = clamp(_fc, 0.0, 1.0);\n"
        "    } else {\n"
        "        v_fog = clamp(_fe, 0.0, 1.0);\n"
        "    }\n"
        "}\n"
    );

    return sb.overflow ? -1 : sb.pos;
}
