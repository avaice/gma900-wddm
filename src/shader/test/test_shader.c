/*
 * test_shader.c - host-side tests for the shader translator and the VS
 * interpreter. Build and run with "make" in this directory (gcc, any PC).
 *
 * The pixel-shader tests run the generated i915 program through a small
 * software model of the Gen3 fragment ISA written here from the field
 * layout in i915_reg.h. That checks the encoder against our reading of the
 * register layout, NOT against real hardware.
 *
 * Copyright (c) 2026 the gma9 authors. MIT license (see LICENSE).
 */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "gma9_shader.h"
#include "d3d9_tokens.h"
#include "i915_reg.h"

static int g_fail, g_pass;

#define CHECK(cond, ...) do { if (cond) g_pass++; else { g_fail++; \
    printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static int near(float a, float b, float eps) { return fabsf(a - b) <= eps; }

/* ------------------------------------------------------------------ */
/* token assembly helpers                                              */
/* ------------------------------------------------------------------ */
#define SWZ(x, y, z, w) ((x) | ((y) << 2) | ((z) << 4) | ((w) << 6))
#define NOSWZ 0xE4u
#define REGTOK(type, n) (0x80000000u | (((uint32_t)(type) & 7u) << 28) | \
                         ((((uint32_t)(type)) & 0x18u) << 8) | (uint32_t)(n))
#define D(type, n, mask)        (REGTOK(type, n) | ((uint32_t)(mask) << 16))
#define DSAT(type, n, mask)     (D(type, n, mask) | (GMA9_SPDM_SATURATE << 20))
#define S(type, n, swz)         (REGTOK(type, n) | ((uint32_t)(swz) << 16))
#define SMOD(type, n, swz, mod) (S(type, n, swz) | ((uint32_t)(mod) << 24))
#define OP(op, len)             ((uint32_t)(op) | ((uint32_t)(len) << 24))   /* SM2+ */
#define OP1(op)                 ((uint32_t)(op))                             /* SM1 */
#define END                     0x0000FFFFu


/* ------------------------------------------------------------------ */
/* Gen3 fragment program model                                         */
/* ------------------------------------------------------------------ */
typedef struct {
    float T[16][4];         /* varyings */
    float C[32][4];         /* constant registers as uploaded */
    float R[16][4], U[3][4], OC[4], OD[4];
    int   killed;
    int   alu, tex;
} SIM;

static float *sim_reg(SIM *s, uint32_t type, uint32_t nr)
{
    switch (type) {
    case REG_TYPE_R:     return s->R[nr & 15];
    case REG_TYPE_T:     return s->T[nr & 15];
    case REG_TYPE_CONST: return s->C[nr & 31];
    case REG_TYPE_OC:    return s->OC;
    case REG_TYPE_OD:    return s->OD;
    case REG_TYPE_U:     return s->U[nr % 3];
    default:             return NULL;
    }
}

static void sim_src(SIM *s, uint32_t type, uint32_t nr, const uint32_t ch[4], float v[4])
{
    float *r = sim_reg(s, type, nr);
    int c;
    for (c = 0; c < 4; c++) {
        uint32_t sel = ch[c] & 7, neg = ch[c] & 8;
        float x = sel < 4 ? (r ? r[sel] : 0.0f) : (sel == 4 ? 0.0f : 1.0f);
        v[c] = neg ? -x : x;
    }
}

/* sample: texel = (u, v, 0.25*sampler, 1) ignoring wrapping */
static void sim_sample(uint32_t samp, const float c[4], float out[4])
{
    out[0] = c[0]; out[1] = c[1]; out[2] = 0.25f * (float)samp; out[3] = 1.0f;
}

static int sim_run(SIM *s, const GMA9_FP *fp)
{
    uint32_t i, n = fp->NumDwords;
    const uint32_t *p = fp->Program;

    if ((p[0] & 0xFFFF0000u) != (uint32_t)_3DSTATE_PIXEL_SHADER_PROGRAM ||
        (p[0] & 0xFFFFu) + 2 != n || ((n - 1) % 3) != 0)
        return -1;
    for (i = 1; i < n; i += 3) {
        uint32_t a0 = p[i], a1 = p[i + 1], a2 = p[i + 2];
        uint32_t op = a0 & (0x1Fu << 24);
        uint32_t dt = (a0 >> 19) & 7, dn = (a0 >> 14) & 15, mask = (a0 >> 10) & 15;
        int sat = (a0 & A0_DEST_SATURATE) != 0;
        float x[4], y[4], z[4], r[4], *d;
        uint32_t ch[4];
        int c;

        if (op == (uint32_t)D0_DCL)
            continue;
        if (op == (uint32_t)T0_TEXLD || op == (uint32_t)T0_TEXLDP ||
            op == (uint32_t)T0_TEXLDB || op == (uint32_t)T0_TEXKILL) {
            uint32_t at = (a1 >> 24) & 7, an = (a1 >> 17) & 31;
            float *cr = sim_reg(s, at, an), co[4];
            if (!cr || !(at == REG_TYPE_R || at == REG_TYPE_T || at == REG_TYPE_OC || at == REG_TYPE_OD))
                return -2;
            memcpy(co, cr, sizeof(co));
            s->tex++;
            if (op == (uint32_t)T0_TEXKILL) {
                if (co[0] < 0 || co[1] < 0 || co[2] < 0 || co[3] < 0)
                    s->killed = 1;
                continue;
            }
            if (op == (uint32_t)T0_TEXLDP) {
                co[0] /= co[3]; co[1] /= co[3]; co[2] /= co[3];
            }
            sim_sample(a0 & 15, co, r);
            d = sim_reg(s, dt, dn);
            if (!d) return -3;
            memcpy(d, r, sizeof(r));
            continue;
        }
        s->alu++;
        ch[0] = (a1 >> 28) & 15; ch[1] = (a1 >> 24) & 15; ch[2] = (a1 >> 20) & 15; ch[3] = (a1 >> 16) & 15;
        sim_src(s, (a0 >> 7) & 7, (a0 >> 2) & 31, ch, x);
        ch[0] = (a1 >> 4) & 15; ch[1] = a1 & 15; ch[2] = (a2 >> 28) & 15; ch[3] = (a2 >> 24) & 15;
        sim_src(s, (a1 >> 13) & 7, (a1 >> 8) & 31, ch, y);
        ch[0] = (a2 >> 12) & 15; ch[1] = (a2 >> 8) & 15; ch[2] = (a2 >> 4) & 15; ch[3] = a2 & 15;
        sim_src(s, (a2 >> 21) & 7, (a2 >> 16) & 31, ch, z);
        for (c = 0; c < 4; c++) {
            switch (op) {
            case A0_ADD: r[c] = x[c] + y[c]; break;
            case A0_MOV: r[c] = x[c]; break;
            case A0_MUL: r[c] = x[c] * y[c]; break;
            case A0_MAD: r[c] = x[c] * y[c] + z[c]; break;
            case A0_DP2ADD: r[c] = x[0] * y[0] + x[1] * y[1] + z[0]; break;
            case A0_DP3: r[c] = x[0] * y[0] + x[1] * y[1] + x[2] * y[2]; break;
            case A0_DP4: r[c] = x[0] * y[0] + x[1] * y[1] + x[2] * y[2] + x[3] * y[3]; break;
            case A0_FRC: r[c] = x[c] - floorf(x[c]); break;
            case A0_RCP: r[c] = 1.0f / x[0]; break;
            case A0_RSQ: r[c] = 1.0f / sqrtf(fabsf(x[0])); break;
            case A0_EXP: r[c] = exp2f(x[0]); break;
            case A0_LOG: r[c] = log2f(fabsf(x[0])); break;
            case A0_CMP: r[c] = x[c] >= 0.0f ? y[c] : z[c]; break;
            case A0_MIN: r[c] = x[c] < y[c] ? x[c] : y[c]; break;
            case A0_MAX: r[c] = x[c] >= y[c] ? x[c] : y[c]; break;
            case A0_SGE: r[c] = x[c] >= y[c] ? 1.0f : 0.0f; break;
            case A0_SLT: r[c] = x[c] < y[c] ? 1.0f : 0.0f; break;
            default: return -4;
            }
            if (sat) r[c] = r[c] < 0 ? 0 : (r[c] > 1 ? 1 : r[c]);
        }
        d = sim_reg(s, dt, dn);
        if (!d || dt == REG_TYPE_T || dt == REG_TYPE_CONST) return -5;
        for (c = 0; c < 4; c++)
            if (mask & (1u << c)) d[c] = r[c];
    }
    return 0;
}

/* upload constants as the UMD would: PSCONST from user c[], TFACTOR etc. */
static void sim_consts(SIM *s, const GMA9_FP *fp, const float user[32][4],
                       const float tfactor[4])
{
    uint32_t i;
    for (i = 0; i < fp->NumConsts; i++) {
        const GMA9_FP_CONST *k = &fp->Consts[i];
        switch (k->Source) {
        case GMA9_FPCONST_PSCONST:   memcpy(s->C[i], user[k->Index], 16); break;
        case GMA9_FPCONST_IMMEDIATE: memcpy(s->C[i], k->Value, 16); break;
        case GMA9_FPCONST_TFACTOR:   memcpy(s->C[i], tfactor, 16); break;
        default: break;
        }
    }
}

/* tiny disassembler for eyeballing */
static void dump_fp(const char *name, const GMA9_FP *fp)
{
    static const char *alu[] = { "nop", "add", "mov", "mul", "mad", "dp2add", "dp3", "dp4",
        "frc", "rcp", "rsq", "exp", "log", "cmp", "min", "max", "flr", "mod", "trc", "sge", "slt",
        "texld", "texldp", "texldb", "texkill", "dcl" };
    static const char *rt = "RTCSOoU";
    uint32_t i;
    printf("-- %s: %u dwords, header 0x%08x, %u consts\n", name, (unsigned)fp->NumDwords,
           (unsigned)fp->Program[0], (unsigned)fp->NumConsts);
    for (i = 1; i + 2 < fp->NumDwords + 0; i += 3) {
        uint32_t a0 = fp->Program[i], op = (a0 >> 24) & 0x1F;
        printf("   %-7s %c%u mask=%x  [%08x %08x %08x]\n", op < 26 ? alu[op] : "?",
               rt[(a0 >> 19) & 7], (unsigned)((a0 >> 14) & 15), (unsigned)((a0 >> 10) & 15),
               (unsigned)a0, (unsigned)fp->Program[i + 1], (unsigned)fp->Program[i + 2]);
    }
}

static int g_dump;

static int compile(const char *name, const uint32_t *tok, size_t n, GMA9_FP *fp)
{
    char err[160];
    int r = gma9_compile_ps(tok, n, fp, err, sizeof(err));
    if (r != 0)
        printf("   (%s: compile error: %s)\n", name, err);
    else if (g_dump)
        dump_fp(name, fp);
    return r;
}

/* ------------------------------------------------------------------ */
/* pixel shader tests                                                  */
/* ------------------------------------------------------------------ */

static void test_ps20_texld_mul(void)
{
    static const uint32_t tok[] = {
        GMA9_PS_VERSION(2, 0),
        OP(GMA9_SIO_DCL, 2), 0x80000000u, D(GMA9_SPR_TEXTURE, 0, 0x3),
        OP(GMA9_SIO_DCL, 2), 0x80000000u | (GMA9_STT_2D << 27), D(GMA9_SPR_SAMPLER, 0, 0xF),
        OP(GMA9_SIO_TEX, 3), D(GMA9_SPR_TEMP, 0, 0xF), S(GMA9_SPR_TEXTURE, 0, NOSWZ), S(GMA9_SPR_SAMPLER, 0, NOSWZ),
        OP(GMA9_SIO_MUL, 3), D(GMA9_SPR_TEMP, 0, 0xF), S(GMA9_SPR_TEMP, 0, NOSWZ), S(GMA9_SPR_CONST, 3, NOSWZ),
        OP(GMA9_SIO_MOV, 2), D(GMA9_SPR_COLOROUT, 0, 0xF), S(GMA9_SPR_TEMP, 0, NOSWZ),
        END
    };
    GMA9_FP fp;
    SIM s;
    float user[32][4], tf[4] = { 0, 0, 0, 0 };
    int r;

    memset(user, 0, sizeof(user));
    user[3][0] = 2; user[3][1] = 3; user[3][2] = 4; user[3][3] = 0.5f;
    r = compile("ps_2_0 texld+mul", tok, sizeof(tok) / 4, &fp);
    CHECK(r == 0, "ps_2_0 texld+mul compiles");
    if (r) return;
    CHECK((fp.Program[0] & 0xFFu) + 2 == fp.NumDwords, "header length %u vs %u dwords",
          (unsigned)(fp.Program[0] & 0xFFu), (unsigned)fp.NumDwords);
    CHECK((fp.Program[0] & 0xFFFF0000u) == (uint32_t)_3DSTATE_PIXEL_SHADER_PROGRAM, "header opcode");
    CHECK(fp.SamplerMask == 1 && fp.SamplerType[0] == GMA9_SAMPLER_2D, "sampler 0 2D");
    CHECK(fp.Inputs == GMA9_FP_IN_TEX(0) && fp.TexCoordSize[0] == 2, "inputs t0 size 2 (got %x/%u)",
          (unsigned)fp.Inputs, (unsigned)fp.TexCoordSize[0]);
    CHECK(fp.NumConsts == 1 && fp.Consts[0].Source == GMA9_FPCONST_PSCONST && fp.Consts[0].Index == 3,
          "constant map c3 -> slot 0");
    memset(&s, 0, sizeof(s));
    s.T[T_TEX0][0] = 0.5f; s.T[T_TEX0][1] = 0.25f;
    sim_consts(&s, &fp, user, tf);
    CHECK(sim_run(&s, &fp) == 0, "sim runs");
    CHECK(near(s.OC[0], 1.0f, 1e-6f) && near(s.OC[1], 0.75f, 1e-6f) &&
          near(s.OC[2], 0.0f, 1e-6f) && near(s.OC[3], 0.5f, 1e-6f),
          "oC0 = %g %g %g %g", s.OC[0], s.OC[1], s.OC[2], s.OC[3]);
}

static void test_ps11_tex_mov(void)
{
    static const uint32_t tok[] = {
        GMA9_PS_VERSION(1, 1),
        OP1(GMA9_SIO_TEX), D(GMA9_SPR_TEXTURE, 0, 0xF),
        OP1(GMA9_SIO_MUL), D(GMA9_SPR_TEMP, 0, 0xF), S(GMA9_SPR_TEXTURE, 0, NOSWZ), S(GMA9_SPR_INPUT, 0, NOSWZ),
        /* add_x2 r0.rgb, r0, c0 -- exercises dst shift and constant */
        OP1(GMA9_SIO_ADD), D(GMA9_SPR_TEMP, 0, 0x7) | (1u << 24), S(GMA9_SPR_TEMP, 0, NOSWZ), S(GMA9_SPR_CONST, 0, NOSWZ),
        END
    };
    GMA9_FP fp;
    SIM s;
    float user[32][4], tf[4] = { 0, 0, 0, 0 };
    int r;

    memset(user, 0, sizeof(user));
    user[0][0] = 0.1f; user[0][1] = 0.1f; user[0][2] = 0.1f; user[0][3] = 0.1f;
    r = compile("ps_1_1 tex+mul+add_x2", tok, sizeof(tok) / 4, &fp);
    CHECK(r == 0, "ps_1_1 compiles");
    if (r) return;
    CHECK((fp.Program[0] & 0xFFu) + 2 == fp.NumDwords, "header length");
    CHECK(fp.Inputs == (GMA9_FP_IN_TEX(0) | GMA9_FP_IN_DIFFUSE), "inputs diffuse + t0");
    memset(&s, 0, sizeof(s));
    s.T[T_TEX0][0] = 0.5f; s.T[T_TEX0][1] = 0.8f;
    s.T[T_DIFFUSE][0] = 0.5f; s.T[T_DIFFUSE][1] = 1.0f; s.T[T_DIFFUSE][2] = 1.0f; s.T[T_DIFFUSE][3] = 0.5f;
    sim_consts(&s, &fp, user, tf);
    CHECK(sim_run(&s, &fp) == 0, "sim runs");
    /* r0 = tex*v0 = (0.25, 0.8, 0, 0.5); rgb = 2*(r0+0.1) = (0.7, 1.8->sat 1, 0.2) */
    CHECK(near(s.OC[0], 0.7f, 1e-6f) && near(s.OC[1], 1.0f, 1e-6f) &&
          near(s.OC[2], 0.2f, 1e-6f) && near(s.OC[3], 0.5f, 1e-6f),
          "ps_1_1 oC0 = %g %g %g %g", s.OC[0], s.OC[1], s.OC[2], s.OC[3]);
}

static void test_ps20_math(void)
{
    /* def c1, 0.5, 2, -1, 0.25
       mad r1, t0, c1, c0        (two different constants -> extra MOV)
       lrp r2, c1.w, r1, t0
       cmp r3, c1.zzzz, r1, r2   (c1.z = -1 < 0 -> r2)
       nrm r4.xyz, t1
       pow r4.w, c1.y, c1.y      (2^2 = 4)
       add r5, r3, r4
       dp2add r5.x, t0, t0, c1.x
       mov oC0, r5 */
    static const uint32_t tok[] = {
        GMA9_PS_VERSION(2, 0),
        OP(GMA9_SIO_DEF, 5), D(GMA9_SPR_CONST, 1, 0xF), 0x3F000000u, 0x40000000u, 0xBF800000u, 0x3E800000u,
        OP(GMA9_SIO_DCL, 2), 0x80000000u, D(GMA9_SPR_TEXTURE, 0, 0xF),
        OP(GMA9_SIO_DCL, 2), 0x80000000u, D(GMA9_SPR_TEXTURE, 1, 0x7),
        OP(GMA9_SIO_MAD, 4), D(GMA9_SPR_TEMP, 1, 0xF), S(GMA9_SPR_TEXTURE, 0, NOSWZ), S(GMA9_SPR_CONST, 1, NOSWZ), S(GMA9_SPR_CONST, 0, NOSWZ),
        OP(GMA9_SIO_LRP, 4), D(GMA9_SPR_TEMP, 2, 0xF), S(GMA9_SPR_CONST, 1, SWZ(3,3,3,3)), S(GMA9_SPR_TEMP, 1, NOSWZ), S(GMA9_SPR_TEXTURE, 0, NOSWZ),
        OP(GMA9_SIO_CMP, 4), D(GMA9_SPR_TEMP, 3, 0xF), S(GMA9_SPR_CONST, 1, SWZ(2,2,2,2)), S(GMA9_SPR_TEMP, 1, NOSWZ), S(GMA9_SPR_TEMP, 2, NOSWZ),
        OP(GMA9_SIO_NRM, 2), D(GMA9_SPR_TEMP, 4, 0x7), S(GMA9_SPR_TEXTURE, 1, NOSWZ),
        OP(GMA9_SIO_POW, 3), D(GMA9_SPR_TEMP, 4, 0x8), S(GMA9_SPR_CONST, 1, SWZ(1,1,1,1)), S(GMA9_SPR_CONST, 1, SWZ(1,1,1,1)),
        OP(GMA9_SIO_ADD, 3), D(GMA9_SPR_TEMP, 5, 0xF), S(GMA9_SPR_TEMP, 3, NOSWZ), S(GMA9_SPR_TEMP, 4, NOSWZ),
        OP(GMA9_SIO_DP2ADD, 4), D(GMA9_SPR_TEMP, 5, 0x1), S(GMA9_SPR_TEXTURE, 0, NOSWZ), S(GMA9_SPR_TEXTURE, 0, NOSWZ), S(GMA9_SPR_CONST, 1, SWZ(0,0,0,0)),
        OP(GMA9_SIO_MOV, 2), D(GMA9_SPR_COLOROUT, 0, 0xF), S(GMA9_SPR_TEMP, 5, NOSWZ),
        END
    };
    GMA9_FP fp;
    SIM s;
    float user[32][4], tf[4] = { 0, 0, 0, 0 };
    float t0[4] = { 0.2f, 0.4f, 0.6f, 0.8f }, t1[3] = { 3, 0, 4 };
    float c1[4] = { 0.5f, 2, -1, 0.25f }, c0[4] = { 0.01f, 0.02f, 0.03f, 0.04f };
    float r1[4], r2[4], ex[4];
    int r, i;

    memset(user, 0, sizeof(user));
    memcpy(user[0], c0, 16);
    r = compile("ps_2_0 math", tok, sizeof(tok) / 4, &fp);
    CHECK(r == 0, "ps_2_0 math compiles");
    if (r) return;
    memset(&s, 0, sizeof(s));
    memcpy(s.T[T_TEX0], t0, 16);
    memcpy(s.T[T_TEX0 + 1], t1, 12);
    sim_consts(&s, &fp, user, tf);
    CHECK(sim_run(&s, &fp) == 0, "sim runs");
    for (i = 0; i < 4; i++) {
        r1[i] = t0[i] * c1[i] + c0[i];
        r2[i] = c1[3] * (r1[i] - t0[i]) + t0[i];
    }
    ex[0] = t0[0] * t0[0] + t0[1] * t0[1] + 0.5f;
    ex[1] = r2[1] + 0.0f;
    ex[2] = r2[2] + 0.8f;
    ex[3] = r2[3] + 4.0f;
    CHECK(near(s.OC[0], ex[0], 1e-5f) && near(s.OC[1], ex[1], 1e-5f) &&
          near(s.OC[2], ex[2], 1e-5f) && near(s.OC[3], ex[3], 1e-4f),
          "math oC0 = %g %g %g %g, want %g %g %g %g", s.OC[0], s.OC[1], s.OC[2], s.OC[3],
          ex[0], ex[1], ex[2], ex[3]);
    {
        /* every instruction may read at most one distinct constant register */
        uint32_t k, bad = 0;
        for (k = 1; k < fp.NumDwords; k += 3) {
            uint32_t a0 = fp.Program[k], a1 = fp.Program[k + 1], a2 = fp.Program[k + 2];
            uint32_t op = a0 & (0x1Fu << 24), cn = 99, t, n;
            if (op == (uint32_t)D0_DCL || op >= (uint32_t)T0_TEXLD) continue;
            t = (a0 >> 7) & 7; n = (a0 >> 2) & 31; if (t == REG_TYPE_CONST) cn = n;
            t = (a1 >> 13) & 7; n = (a1 >> 8) & 31; if (t == REG_TYPE_CONST) { if (cn != 99 && cn != n) bad++; cn = n; }
            t = (a2 >> 21) & 7; n = (a2 >> 16) & 31; if (t == REG_TYPE_CONST && cn != 99 && cn != n) bad++;
        }
        CHECK(bad == 0, "one-constant-per-instruction rule (%u violations)", (unsigned)bad);
    }
}

static void test_ps20_sincos_kill(void)
{
    /* sincos r0.xy, c0.x, c1, c2 ; texkill t0 ; mov oC0, r0 */
    static const uint32_t tok[] = {
        GMA9_PS_VERSION(2, 0),
        OP(GMA9_SIO_DCL, 2), 0x80000000u, D(GMA9_SPR_TEXTURE, 0, 0xF),
        OP(GMA9_SIO_SINCOS, 4), D(GMA9_SPR_TEMP, 0, 0x3), S(GMA9_SPR_CONST, 0, SWZ(0,0,0,0)), S(GMA9_SPR_CONST, 1, NOSWZ), S(GMA9_SPR_CONST, 2, NOSWZ),
        OP(GMA9_SIO_TEXKILL, 1), D(GMA9_SPR_TEXTURE, 0, 0xF),
        OP(GMA9_SIO_MOV, 2), D(GMA9_SPR_TEMP, 0, 0xC), S(GMA9_SPR_TEXTURE, 0, NOSWZ),
        OP(GMA9_SIO_MOV, 2), D(GMA9_SPR_COLOROUT, 0, 0xF), S(GMA9_SPR_TEMP, 0, NOSWZ),
        END
    };
    static const float angles[] = { 0.0f, 0.5f, 1.5707963f, 3.0f, -2.0f, 10.0f, -7.5f };
    GMA9_FP fp;
    SIM s;
    float user[32][4], tf[4] = { 0, 0, 0, 0 }, maxerr = 0;
    unsigned i;
    int r;

    r = compile("ps_2_0 sincos+texkill", tok, sizeof(tok) / 4, &fp);
    CHECK(r == 0, "sincos compiles");
    if (r) return;
    CHECK(fp.UsesKill == 1, "UsesKill set");
    for (i = 0; i < sizeof(angles) / sizeof(angles[0]); i++) {
        memset(&s, 0, sizeof(s));
        memset(user, 0, sizeof(user));
        user[0][0] = angles[i];
        s.T[T_TEX0][0] = 1; s.T[T_TEX0][1] = 1; s.T[T_TEX0][2] = 1; s.T[T_TEX0][3] = -1; /* w<0 must NOT kill */
        sim_consts(&s, &fp, user, tf);
        CHECK(sim_run(&s, &fp) == 0, "sim runs");
        if (fabsf(s.OC[0] - cosf(angles[i])) > maxerr) maxerr = fabsf(s.OC[0] - cosf(angles[i]));
        if (fabsf(s.OC[1] - sinf(angles[i])) > maxerr) maxerr = fabsf(s.OC[1] - sinf(angles[i]));
        CHECK(!s.killed, "texkill ignores w");
    }
    CHECK(maxerr < 0.002f, "sincos max error %g", maxerr);
    memset(&s, 0, sizeof(s));
    s.T[T_TEX0][0] = 1; s.T[T_TEX0][1] = -0.1f;
    sim_consts(&s, &fp, user, tf);
    sim_run(&s, &fp);
    CHECK(s.killed, "texkill kills on negative y");
}

static void test_ps20_dependent(void)
{
    /* texld r0, t0, s0 ; texld r1, r0, s1 (dependent) ; mul_sat oC0... via r2 */
    static const uint32_t tok[] = {
        GMA9_PS_VERSION(2, 0),
        OP(GMA9_SIO_DCL, 2), 0x80000000u, D(GMA9_SPR_TEXTURE, 0, 0x3),
        OP(GMA9_SIO_DCL, 2), 0x80000000u | (GMA9_STT_2D << 27), D(GMA9_SPR_SAMPLER, 0, 0xF),
        OP(GMA9_SIO_DCL, 2), 0x80000000u | (GMA9_STT_CUBE << 27), D(GMA9_SPR_SAMPLER, 1, 0xF),
        OP(GMA9_SIO_TEX, 3), D(GMA9_SPR_TEMP, 0, 0xF), S(GMA9_SPR_TEXTURE, 0, NOSWZ), S(GMA9_SPR_SAMPLER, 0, NOSWZ),
        OP(GMA9_SIO_ADD, 3), D(GMA9_SPR_TEMP, 0, 0xF), S(GMA9_SPR_TEMP, 0, NOSWZ), S(GMA9_SPR_TEMP, 0, NOSWZ),
        OP(GMA9_SIO_TEX, 3), D(GMA9_SPR_TEMP, 1, 0xF), S(GMA9_SPR_TEMP, 0, NOSWZ), S(GMA9_SPR_SAMPLER, 1, NOSWZ),
        OP(GMA9_SIO_MOV, 2), DSAT(GMA9_SPR_COLOROUT, 0, 0xF), S(GMA9_SPR_TEMP, 1, NOSWZ),
        END
    };
    GMA9_FP fp;
    SIM s;
    float user[32][4], tf[4] = { 0, 0, 0, 0 };
    int r;

    memset(user, 0, sizeof(user));
    r = compile("ps_2_0 dependent read", tok, sizeof(tok) / 4, &fp);
    CHECK(r == 0, "dependent read compiles");
    if (r) return;
    CHECK(fp.SamplerType[1] == GMA9_SAMPLER_CUBE && fp.SamplerMask == 3, "sampler 1 cube");
    memset(&s, 0, sizeof(s));
    s.T[T_TEX0][0] = 0.2f; s.T[T_TEX0][1] = 0.3f;
    sim_consts(&s, &fp, user, tf);
    CHECK(sim_run(&s, &fp) == 0, "sim runs");
    CHECK(near(s.OC[0], 0.4f, 1e-6f) && near(s.OC[1], 0.6f, 1e-6f) && near(s.OC[2], 0.25f, 1e-6f),
          "dependent oC0 = %g %g %g %g", s.OC[0], s.OC[1], s.OC[2], s.OC[3]);
}

static void test_ps14_phase(void)
{
    /* ps_1_4: texld r0, t0 ; texcrd r1.rgb, t1 ; phase ; texld r2, r0 ;
       mul r0, r2, r1 ; (r0 is the result) */
    static const uint32_t tok[] = {
        GMA9_PS_VERSION(1, 4),
        OP1(GMA9_SIO_TEX), D(GMA9_SPR_TEMP, 0, 0xF), S(GMA9_SPR_TEXTURE, 0, NOSWZ),
        OP1(GMA9_SIO_TEXCOORD), D(GMA9_SPR_TEMP, 1, 0x7), S(GMA9_SPR_TEXTURE, 1, NOSWZ),
        OP1(GMA9_SIO_PHASE),
        OP1(GMA9_SIO_TEX), D(GMA9_SPR_TEMP, 2, 0xF), S(GMA9_SPR_TEMP, 0, NOSWZ),
        OP1(GMA9_SIO_MUL), D(GMA9_SPR_TEMP, 0, 0xF), S(GMA9_SPR_TEMP, 2, NOSWZ), S(GMA9_SPR_TEMP, 1, NOSWZ),
        END
    };
    GMA9_FP fp;
    SIM s;
    float user[32][4], tf[4] = { 0, 0, 0, 0 };
    int r;

    memset(user, 0, sizeof(user));
    r = compile("ps_1_4 phase", tok, sizeof(tok) / 4, &fp);
    CHECK(r == 0, "ps_1_4 compiles");
    if (r) return;
    CHECK(fp.SamplerMask == 0x5, "ps_1_4 samplers 0 and 2 (mask %x)", (unsigned)fp.SamplerMask);
    memset(&s, 0, sizeof(s));
    s.T[T_TEX0][0] = 0.5f; s.T[T_TEX0][1] = 0.25f;
    s.T[T_TEX0 + 1][0] = 0.5f; s.T[T_TEX0 + 1][1] = 1.0f; s.T[T_TEX0 + 1][2] = 1.0f;
    sim_consts(&s, &fp, user, tf);
    CHECK(sim_run(&s, &fp) == 0, "sim runs");
    /* r0 = (0.5, 0.25, 0, 1); r2 = sample2(r0) = (0.5, 0.25, 0.5, 1); r1 = (0.5,1,1,0)
       r0 = r2*r1 = (0.25, 0.25, 0.5, 0) -- r1.w was never written (0) */
    CHECK(near(s.OC[0], 0.25f, 1e-6f) && near(s.OC[1], 0.25f, 1e-6f) && near(s.OC[2], 0.5f, 1e-6f),
          "ps_1_4 oC0 = %g %g %g %g", s.OC[0], s.OC[1], s.OC[2], s.OC[3]);
}

static void test_ps20_partial_color_depth(void)
{
    /* mov oC0.rgb, t0 ; mov oC0.a, c0.x ; mov oDepth, c0.y  (oC0 written twice -> redirect) */
    static const uint32_t tok[] = {
        GMA9_PS_VERSION(2, 0),
        OP(GMA9_SIO_DCL, 2), 0x80000000u, D(GMA9_SPR_TEXTURE, 0, 0x7),
        OP(GMA9_SIO_MOV, 2), D(GMA9_SPR_COLOROUT, 0, 0x7), S(GMA9_SPR_TEXTURE, 0, NOSWZ),
        OP(GMA9_SIO_MOV, 2), D(GMA9_SPR_COLOROUT, 0, 0x8), S(GMA9_SPR_CONST, 0, SWZ(0,0,0,0)),
        OP(GMA9_SIO_MOV, 2), D(GMA9_SPR_DEPTHOUT, 0, 0x1), S(GMA9_SPR_CONST, 0, SWZ(1,1,1,1)),
        END
    };
    GMA9_FP fp;
    SIM s;
    float user[32][4], tf[4] = { 0, 0, 0, 0 };
    int r;

    memset(user, 0, sizeof(user));
    user[0][0] = 0.75f; user[0][1] = 0.125f;
    r = compile("ps_2_0 partial oC0 + oDepth", tok, sizeof(tok) / 4, &fp);
    CHECK(r == 0, "partial oC0 compiles");
    if (r) return;
    CHECK(fp.WritesDepth == 1 && fp.TexCoordSize[0] == 3, "WritesDepth and t0 size 3");
    memset(&s, 0, sizeof(s));
    s.T[T_TEX0][0] = 0.1f; s.T[T_TEX0][1] = 0.2f; s.T[T_TEX0][2] = 0.3f;
    sim_consts(&s, &fp, user, tf);
    CHECK(sim_run(&s, &fp) == 0, "sim runs");
    CHECK(near(s.OC[0], 0.1f, 1e-6f) && near(s.OC[2], 0.3f, 1e-6f) && near(s.OC[3], 0.75f, 1e-6f),
          "partial oC0 = %g %g %g %g", s.OC[0], s.OC[1], s.OC[2], s.OC[3]);
    CHECK(near(s.OD[3], 0.125f, 1e-6f), "depth in oD.w = %g", s.OD[3]);
}

static void test_ps_reject(void)
{
    static const uint32_t ps30[] = { GMA9_PS_VERSION(3, 0), END };
    static const uint32_t texbem[] = {
        GMA9_PS_VERSION(1, 1),
        OP1(GMA9_SIO_TEX), D(GMA9_SPR_TEXTURE, 0, 0xF),
        OP1(GMA9_SIO_TEXBEM), D(GMA9_SPR_TEXTURE, 1, 0xF), S(GMA9_SPR_TEXTURE, 0, NOSWZ),
        OP1(GMA9_SIO_MOV), D(GMA9_SPR_TEMP, 0, 0xF), S(GMA9_SPR_TEXTURE, 1, NOSWZ),
        END
    };
    GMA9_FP fp;
    char err[128];
    CHECK(gma9_compile_ps(ps30, 2, &fp, err, sizeof(err)) < 0 && err[0], "ps_3_0 rejected");
    CHECK(gma9_compile_ps(texbem, sizeof(texbem) / 4, &fp, err, sizeof(err)) < 0 && err[0],
          "texbem rejected (%s)", err);
}

static void test_ff_modulate(void)
{
    GMA9_FF_STATE ff;
    GMA9_FP fp;
    SIM s;
    float user[32][4], tf[4] = { 0.5f, 0.5f, 0.5f, 0.5f };
    int r;

    memset(&ff, 0, sizeof(ff));
    ff.Stage[0].ColorOp = GMA9_TOP_MODULATE;
    ff.Stage[0].ColorArg1 = GMA9_TA_TEXTURE;
    ff.Stage[0].ColorArg2 = GMA9_TA_DIFFUSE;
    ff.Stage[0].AlphaOp = GMA9_TOP_SELECTARG1;
    ff.Stage[0].AlphaArg1 = GMA9_TA_TEXTURE;
    ff.Stage[0].ResultArg = GMA9_TA_CURRENT;
    ff.Stage[0].TextureBound = 1;
    ff.Stage[0].SamplerType = GMA9_SAMPLER_2D;
    ff.Stage[1].ColorOp = GMA9_TOP_ADD;     /* + tfactor */
    ff.Stage[1].ColorArg1 = GMA9_TA_CURRENT;
    ff.Stage[1].ColorArg2 = GMA9_TA_TFACTOR;
    ff.Stage[1].AlphaOp = GMA9_TOP_DISABLE;
    ff.Stage[2].ColorOp = GMA9_TOP_DISABLE;
    r = gma9_build_ff_ps(&ff, &fp);
    CHECK(r == 0, "FF build returns 0 (got %d)", r);
    if (g_dump) dump_fp("FF modulate + add tfactor", &fp);
    CHECK((fp.Program[0] & 0xFFu) + 2 == fp.NumDwords, "FF header length");
    CHECK(fp.Inputs == (GMA9_FP_IN_DIFFUSE | GMA9_FP_IN_TEX(0)), "FF inputs");
    memset(&s, 0, sizeof(s));
    memset(user, 0, sizeof(user));
    s.T[T_TEX0][0] = 0.5f; s.T[T_TEX0][1] = 0.4f;
    s.T[T_DIFFUSE][0] = 0.5f; s.T[T_DIFFUSE][1] = 0.5f; s.T[T_DIFFUSE][2] = 1.0f; s.T[T_DIFFUSE][3] = 0.3f;
    sim_consts(&s, &fp, user, tf);
    CHECK(sim_run(&s, &fp) == 0, "sim runs");
    /* stage0: rgb = tex*diff = (0.25,0.2,0), a = tex.a = 1; stage1 rgb += 0.5 */
    CHECK(near(s.OC[0], 0.75f, 1e-6f) && near(s.OC[1], 0.7f, 1e-6f) &&
          near(s.OC[2], 0.5f, 1e-6f) && near(s.OC[3], 1.0f, 1e-6f),
          "FF oC0 = %g %g %g %g", s.OC[0], s.OC[1], s.OC[2], s.OC[3]);

    /* no stages: output diffuse */
    memset(&ff, 0, sizeof(ff));
    ff.Stage[0].ColorOp = GMA9_TOP_DISABLE;
    r = gma9_build_ff_ps(&ff, &fp);
    memset(&s, 0, sizeof(s));
    s.T[T_DIFFUSE][0] = 0.1f; s.T[T_DIFFUSE][3] = 0.9f;
    sim_consts(&s, &fp, user, tf);
    CHECK(r == 0 && sim_run(&s, &fp) == 0 && near(s.OC[0], 0.1f, 1e-6f) && near(s.OC[3], 0.9f, 1e-6f),
          "FF disabled = diffuse");

    /* dotproduct3 + specular */
    memset(&ff, 0, sizeof(ff));
    ff.Stage[0].ColorOp = GMA9_TOP_DOTPRODUCT3;
    ff.Stage[0].ColorArg1 = GMA9_TA_TEXTURE;
    ff.Stage[0].ColorArg2 = GMA9_TA_DIFFUSE;
    ff.Stage[0].AlphaOp = GMA9_TOP_SELECTARG1;
    ff.Stage[0].AlphaArg1 = GMA9_TA_DIFFUSE;
    ff.Stage[0].TextureBound = 1;
    ff.SpecularEnable = 1;
    r = gma9_build_ff_ps(&ff, &fp);
    memset(&s, 0, sizeof(s));
    s.T[T_TEX0][0] = 1.0f; s.T[T_TEX0][1] = 0.5f;        /* tex = (1, .5, 0, 1) */
    s.T[T_DIFFUSE][0] = 1.0f; s.T[T_DIFFUSE][1] = 0.5f; s.T[T_DIFFUSE][2] = 0.5f;
    s.T[T_SPECULAR][2] = 0.25f;
    sim_consts(&s, &fp, user, tf);
    /* 4*((0.5*0.5) + 0 + (-0.5*0)) = 1.0 ; specular adds 0.25 to blue -> sat 1 */
    CHECK(r == 0 && sim_run(&s, &fp) == 0 && near(s.OC[0], 1.0f, 1e-6f) && near(s.OC[2], 1.0f, 1e-6f),
          "FF dot3 = %g %g %g %g", s.OC[0], s.OC[1], s.OC[2], s.OC[3]);
}

/* ------------------------------------------------------------------ */
/* vertex shader tests                                                 */
/* ------------------------------------------------------------------ */

static int parse_vs(const char *name, const uint32_t *tok, size_t n, GMA9_VS *vs)
{
    char err[160];
    int r = gma9_parse_vs(tok, n, vs, err, sizeof(err));
    if (r)
        printf("   (%s: parse error: %s)\n", name, err);
    return r;
}

static void test_vs_passthrough(void)
{
    static const uint32_t tok[] = {
        GMA9_VS_VERSION(1, 1),
        OP1(GMA9_SIO_DCL), 0x80000000u | GMA9_DECLUSAGE_POSITION, D(GMA9_SPR_INPUT, 0, 0xF),
        OP1(GMA9_SIO_DCL), 0x80000000u | GMA9_DECLUSAGE_TEXCOORD, D(GMA9_SPR_INPUT, 3, 0xF),
        OP1(GMA9_SIO_MOV), D(GMA9_SPR_RASTOUT, GMA9_SRO_POSITION, 0xF), S(GMA9_SPR_INPUT, 0, NOSWZ),
        OP1(GMA9_SIO_MOV), D(GMA9_SPR_TEXCRDOUT, 0, 0x3), S(GMA9_SPR_INPUT, 3, NOSWZ),
        END
    };
    GMA9_VS vs;
    float in[GMA9_VS_MAX_INPUTS][4], out[GMA9_VSOUT_COUNT][4];
    GMA9_VS_CONSTS c = { 0, 0, 0 };

    memset(in, 0, sizeof(in));
    in[0][0] = 1; in[0][1] = 2; in[0][2] = 3; in[0][3] = 1;
    in[3][0] = 0.25f; in[3][1] = 0.75f;
    if (parse_vs("passthrough", tok, sizeof(tok) / 4, &vs)) { CHECK(0, "passthrough parses"); return; }
    CHECK(vs.NumInputs == 2 && vs.Inputs[1].Reg == 3 && vs.Inputs[1].Usage == GMA9_DECLUSAGE_TEXCOORD,
          "input decls");
    CHECK(vs.OutputMask == ((1u << GMA9_VSOUT_POS) | (1u << GMA9_VSOUT_T0)) && vs.OutputTexSize[0] == 2,
          "output mask/size");
    gma9_run_vs(&vs, &c, (const float (*)[4])in, out);
    CHECK(out[0][0] == 1 && out[0][1] == 2 && out[0][2] == 3 && out[0][3] == 1, "oPos");
    CHECK(out[GMA9_VSOUT_T0][0] == 0.25f && out[GMA9_VSOUT_T0][1] == 0.75f &&
          out[GMA9_VSOUT_T0][3] == 1.0f, "oT0 + default w");
    CHECK(out[GMA9_VSOUT_D0][0] == 1.0f && out[GMA9_VSOUT_D1][0] == 0.0f, "color defaults");
    gma9_free_vs(&vs);
}

static void test_vs_m4x4(void)
{
    /* m4x4 oPos, v0, c4 ; dp3 r0.x, v1, c8 ; max r0.x, r0.x, c9.x ; mul oD0, r0.x, c10 */
    static const uint32_t tok[] = {
        GMA9_VS_VERSION(2, 0),
        OP(GMA9_SIO_DCL, 2), 0x80000000u | GMA9_DECLUSAGE_POSITION, D(GMA9_SPR_INPUT, 0, 0xF),
        OP(GMA9_SIO_DCL, 2), 0x80000000u | GMA9_DECLUSAGE_NORMAL, D(GMA9_SPR_INPUT, 1, 0xF),
        OP(GMA9_SIO_M4x4, 3), D(GMA9_SPR_RASTOUT, GMA9_SRO_POSITION, 0xF), S(GMA9_SPR_INPUT, 0, NOSWZ), S(GMA9_SPR_CONST, 4, NOSWZ),
        OP(GMA9_SIO_DP3, 3), D(GMA9_SPR_TEMP, 0, 0x1), S(GMA9_SPR_INPUT, 1, NOSWZ), S(GMA9_SPR_CONST, 8, NOSWZ),
        OP(GMA9_SIO_MAX, 3), D(GMA9_SPR_TEMP, 0, 0x1), S(GMA9_SPR_TEMP, 0, NOSWZ), S(GMA9_SPR_CONST, 9, SWZ(0,0,0,0)),
        OP(GMA9_SIO_MUL, 3), D(GMA9_SPR_ATTROUT, 0, 0xF), S(GMA9_SPR_TEMP, 0, SWZ(0,0,0,0)), S(GMA9_SPR_CONST, 10, NOSWZ),
        END
    };
    static float F[256][4];
    GMA9_VS vs;
    float in[GMA9_VS_MAX_INPUTS][4], out[GMA9_VSOUT_COUNT][4];
    GMA9_VS_CONSTS c;
    int i;

    memset(F, 0, sizeof(F));
    /* rows of a matrix: scale 2, translate (10, 20, 30) */
    F[4][0] = 2; F[4][3] = 10;
    F[5][1] = 2; F[5][3] = 20;
    F[6][2] = 2; F[6][3] = 30;
    F[7][3] = 1;
    F[8][0] = 0; F[8][1] = 0; F[8][2] = 1;      /* light dir */
    F[10][0] = 1; F[10][1] = 0.5f; F[10][2] = 0.25f; F[10][3] = 1;
    c.F = (const float (*)[4])F; c.I = 0; c.B = 0;
    memset(in, 0, sizeof(in));
    in[0][0] = 1; in[0][1] = 2; in[0][2] = 3; in[0][3] = 1;
    in[1][2] = 0.5f;
    if (parse_vs("m4x4", tok, sizeof(tok) / 4, &vs)) { CHECK(0, "m4x4 parses"); return; }
    gma9_run_vs(&vs, &c, (const float (*)[4])in, out);
    CHECK(out[0][0] == 12 && out[0][1] == 24 && out[0][2] == 36 && out[0][3] == 1,
          "m4x4 oPos = %g %g %g %g", out[0][0], out[0][1], out[0][2], out[0][3]);
    for (i = 0; i < 4; i++)
        CHECK(near(out[GMA9_VSOUT_D0][i], 0.5f * F[10][i], 1e-6f), "lighting D0[%d] = %g", i, out[GMA9_VSOUT_D0][i]);
    gma9_free_vs(&vs);
}

static void test_vs_flow(void)
{
    /* defi i0, 3, 0, 1, 0
       def c20, 0, 0, 0, 0
       mov r0, c20
       loop aL, i0
         add r0, r0, c[aL + 5]       (c5 + c6 + c7)
       endloop
       if b0
         add r0, r0, c20.yyyy  (nothing, keeps structure)
       else
         rcp r0.w, c20.x       (b0 = false path: w = FLT_MAX)
       endif
       call l1
       mov oPos, r0
       ret
       label l1
         rep i1                (i1 from runtime: 2)
           add r0.y, r0.y, c8.y
         endrep
       ret */
    static const uint32_t tok[] = {
        GMA9_VS_VERSION(2, 0),
        OP(GMA9_SIO_DEFI, 5), D(GMA9_SPR_CONSTINT, 0, 0xF), 3, 0, 1, 0,
        OP(GMA9_SIO_DEF, 5), D(GMA9_SPR_CONST, 20, 0xF), 0, 0, 0, 0,
        OP(GMA9_SIO_MOV, 2), D(GMA9_SPR_TEMP, 0, 0xF), S(GMA9_SPR_CONST, 20, NOSWZ),
        OP(GMA9_SIO_LOOP, 2), S(GMA9_SPR_LOOP, 0, NOSWZ), S(GMA9_SPR_CONSTINT, 0, NOSWZ),
        OP(GMA9_SIO_ADD, 4), D(GMA9_SPR_TEMP, 0, 0xF), S(GMA9_SPR_TEMP, 0, NOSWZ),
            S(GMA9_SPR_CONST, 5, NOSWZ) | GMA9_SP_RELATIVE, S(GMA9_SPR_LOOP, 0, SWZ(0,0,0,0)),
        OP(GMA9_SIO_ENDLOOP, 0),
        OP(GMA9_SIO_IF, 1), S(GMA9_SPR_CONSTBOOL, 0, NOSWZ),
        OP(GMA9_SIO_ADD, 3), D(GMA9_SPR_TEMP, 0, 0xF), S(GMA9_SPR_TEMP, 0, NOSWZ), S(GMA9_SPR_CONST, 20, SWZ(1,1,1,1)),
        OP(GMA9_SIO_ELSE, 0),
        OP(GMA9_SIO_RCP, 2), D(GMA9_SPR_TEMP, 0, 0x8), S(GMA9_SPR_CONST, 20, SWZ(0,0,0,0)),
        OP(GMA9_SIO_ENDIF, 0),
        OP(GMA9_SIO_CALL, 1), S(GMA9_SPR_LABEL, 1, NOSWZ),
        OP(GMA9_SIO_MOV, 2), D(GMA9_SPR_RASTOUT, 0, 0xF), S(GMA9_SPR_TEMP, 0, NOSWZ),
        OP(GMA9_SIO_RET, 0),
        OP(GMA9_SIO_LABEL, 1), S(GMA9_SPR_LABEL, 1, NOSWZ),
        OP(GMA9_SIO_REP, 1), S(GMA9_SPR_CONSTINT, 1, NOSWZ),
        OP(GMA9_SIO_ADD, 3), D(GMA9_SPR_TEMP, 0, 0x2), S(GMA9_SPR_TEMP, 0, NOSWZ), S(GMA9_SPR_CONST, 8, NOSWZ),
        OP(GMA9_SIO_ENDREP, 0),
        OP(GMA9_SIO_RET, 0),
        END
    };
    static float F[256][4];
    static int32_t I[16][4];
    static uint32_t B[16];
    GMA9_VS vs;
    float in[GMA9_VS_MAX_INPUTS][4], out[GMA9_VSOUT_COUNT][4];
    GMA9_VS_CONSTS c;

    memset(F, 0, sizeof(F)); memset(I, 0, sizeof(I)); memset(B, 0, sizeof(B));
    F[5][0] = 1; F[6][0] = 2; F[7][0] = 4; F[8][0] = 100;
    F[8][1] = 0.5f;
    F[20][0] = 99;          /* must be overridden by def */
    I[0][0] = 50;           /* must be overridden by defi */
    I[1][0] = 2;
    c.F = (const float (*)[4])F; c.I = (const int32_t (*)[4])I; c.B = B;
    memset(in, 0, sizeof(in));
    if (parse_vs("flow", tok, sizeof(tok) / 4, &vs)) { CHECK(0, "flow parses"); return; }
    gma9_run_vs(&vs, &c, (const float (*)[4])in, out);
    CHECK(out[0][0] == 7.0f, "loop with aL-relative constants: %g (want 7)", out[0][0]);
    CHECK(out[0][1] == 1.0f, "call + rep: %g (want 1)", out[0][1]);
    CHECK(out[0][3] > 1e30f, "else branch taken, rcp(0) large: %g", out[0][3]);
    B[0] = 1;
    gma9_run_vs(&vs, &c, (const float (*)[4])in, out);
    CHECK(out[0][3] == 0.0f, "if branch taken when b0 = true");
    gma9_free_vs(&vs);
}

static void test_vs_math(void)
{
    /* vs_1_1:
       lit oT0, v0              (x=N.L 0.5, y=N.H 0.5, w=power 2 -> z = 0.25)
       expp oT1, v1.w           (w = 2.5 -> 4, 0.5, 2^2.5, 1)
       logp oT2, v1.x           (x = 8 -> 3, 1, 3, 1)
       mov a0.x, v2.x           (2.7 -> floor 2)
       mov oT3, c[a0.x + 1]     (c3)
       rsq oT4, v1.x            (1/sqrt 8)
       dst oT5, v3, v4          */
    static const uint32_t tok[] = {
        GMA9_VS_VERSION(1, 1),
        OP1(GMA9_SIO_LIT), D(GMA9_SPR_TEXCRDOUT, 0, 0xF), S(GMA9_SPR_INPUT, 0, NOSWZ),
        OP1(GMA9_SIO_EXPP), D(GMA9_SPR_TEXCRDOUT, 1, 0xF), S(GMA9_SPR_INPUT, 1, SWZ(3,3,3,3)),
        OP1(GMA9_SIO_LOGP), D(GMA9_SPR_TEXCRDOUT, 2, 0xF), S(GMA9_SPR_INPUT, 1, SWZ(0,0,0,0)),
        OP1(GMA9_SIO_MOV), D(GMA9_SPR_ADDR, 0, 0x1), S(GMA9_SPR_INPUT, 2, SWZ(0,0,0,0)),
        OP1(GMA9_SIO_MOV), D(GMA9_SPR_TEXCRDOUT, 3, 0xF), S(GMA9_SPR_CONST, 1, NOSWZ) | GMA9_SP_RELATIVE,
        OP1(GMA9_SIO_RSQ), D(GMA9_SPR_TEXCRDOUT, 4, 0xF), S(GMA9_SPR_INPUT, 1, SWZ(0,0,0,0)),
        OP1(GMA9_SIO_DST), D(GMA9_SPR_TEXCRDOUT, 5, 0xF), S(GMA9_SPR_INPUT, 3, NOSWZ), S(GMA9_SPR_INPUT, 4, NOSWZ),
        OP1(GMA9_SIO_MOV), D(GMA9_SPR_RASTOUT, 0, 0xF), S(GMA9_SPR_INPUT, 0, NOSWZ),
        END
    };
    static float F[256][4];
    GMA9_VS vs;
    float in[GMA9_VS_MAX_INPUTS][4], out[GMA9_VSOUT_COUNT][4];
    GMA9_VS_CONSTS c;
    float *t;

    memset(F, 0, sizeof(F));
    F[3][0] = 33; F[3][3] = 3;
    c.F = (const float (*)[4])F; c.I = 0; c.B = 0;
    memset(in, 0, sizeof(in));
    in[0][0] = 0.5f; in[0][1] = 0.5f; in[0][3] = 2.0f;
    in[1][0] = 8.0f; in[1][3] = 2.5f;
    in[2][0] = 2.7f;
    in[3][1] = 3; in[3][2] = 5;
    in[4][1] = 7; in[4][3] = 9;
    if (parse_vs("vs math", tok, sizeof(tok) / 4, &vs)) { CHECK(0, "vs math parses"); return; }
    CHECK(vs.NumInputs == 5 && vs.Inputs[0].Usage == 0xFF, "vs_1_1 without dcl lists used v# (%u)",
          (unsigned)vs.NumInputs);
    gma9_run_vs(&vs, &c, (const float (*)[4])in, out);
    t = out[GMA9_VSOUT_T0];
    CHECK(t[0] == 1 && t[1] == 0.5f && near(t[2], 0.25f, 1e-6f) && t[3] == 1, "lit");
    t = out[GMA9_VSOUT_T0 + 1];
    CHECK(t[0] == 4 && t[1] == 0.5f && near(t[2], 5.656854f, 1e-4f) && t[3] == 1, "expp vs_1_1 = %g %g %g %g",
          t[0], t[1], t[2], t[3]);
    t = out[GMA9_VSOUT_T0 + 2];
    CHECK(t[0] == 3 && t[1] == 1 && near(t[2], 3, 1e-6f) && t[3] == 1, "logp vs_1_1 = %g %g %g %g",
          t[0], t[1], t[2], t[3]);
    t = out[GMA9_VSOUT_T0 + 3];
    CHECK(t[0] == 33 && t[3] == 3, "a0-relative constant (floor 2.7 = 2): %g", t[0]);
    t = out[GMA9_VSOUT_T0 + 4];
    CHECK(near(t[0], 0.35355339f, 1e-6f), "rsq");
    t = out[GMA9_VSOUT_T0 + 5];
    CHECK(t[0] == 1 && t[1] == 21 && t[2] == 5 && t[3] == 9, "dst");
    gma9_free_vs(&vs);
}

static void test_vs_reject(void)
{
    static const uint32_t vs30[] = { GMA9_VS_VERSION(3, 0), END };
    static const uint32_t unbalanced[] = {
        GMA9_VS_VERSION(2, 0),
        OP(GMA9_SIO_REP, 1), S(GMA9_SPR_CONSTINT, 0, NOSWZ),
        END
    };
    GMA9_VS vs;
    char err[128];
    CHECK(gma9_parse_vs(vs30, 2, &vs, err, sizeof(err)) < 0 && err[0], "vs_3_0 rejected");
    CHECK(gma9_parse_vs(unbalanced, sizeof(unbalanced) / 4, &vs, err, sizeof(err)) < 0 &&
          vs.Insns == NULL, "unbalanced rep rejected (%s)", err);
}

int main(int argc, char **argv)
{
    g_dump = (argc > 1 && strcmp(argv[1], "-d") == 0);
    test_ps20_texld_mul();
    test_ps11_tex_mov();
    test_ps20_math();
    test_ps20_sincos_kill();
    test_ps20_dependent();
    test_ps14_phase();
    test_ps20_partial_color_depth();
    test_ps_reject();
    test_ff_modulate();
    test_vs_passthrough();
    test_vs_m4x4();
    test_vs_flow();
    test_vs_math();
    test_vs_reject();
    printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
