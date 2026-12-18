/*
 * shader_decode.c - D3D9 shader token decoder (shared by PS and VS paths).
 *
 * Token stream layout (D3D9 DDK "Shader Code Format"):
 *   version token, then instructions until D3DSIO_END.
 *   Instruction token: bits 15:0 opcode, 23:16 control, 27:24 length
 *   (number of following tokens; only filled in for shader model 2+),
 *   bit 28 predicated, bit 30 co-issue, bit 31 = 0.
 *   Parameter tokens have bit 31 = 1. DEF's four values are raw floats.
 * For model 1.x the length field is 0, so we count the following tokens
 * that have bit 31 set (DEF is special-cased: 1 + 4 raw tokens).
 *
 * Copyright (c) 2026 the gma9 authors. MIT license (see LICENSE).
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "shader_internal.h"

void gma9_set_err(char *err, size_t errlen, const char *fmt, ...)
{
    va_list ap;
    if (!err || !errlen)
        return;
    va_start(ap, fmt);
#if defined(_MSC_VER) && (_MSC_VER < 1900)
    _vsnprintf(err, errlen, fmt, ap);
    err[errlen - 1] = 0;
#else
    vsnprintf(err, errlen, fmt, ap);
#endif
    va_end(ap);
}

static int op_has_no_dst(uint32_t op)
{
    switch (op) {
    case GMA9_SIO_NOP: case GMA9_SIO_PHASE:
    case GMA9_SIO_CALL: case GMA9_SIO_CALLNZ: case GMA9_SIO_LOOP:
    case GMA9_SIO_RET: case GMA9_SIO_ENDLOOP: case GMA9_SIO_LABEL:
    case GMA9_SIO_REP: case GMA9_SIO_ENDREP: case GMA9_SIO_IF:
    case GMA9_SIO_IFC: case GMA9_SIO_ELSE: case GMA9_SIO_ENDIF:
    case GMA9_SIO_BREAK: case GMA9_SIO_BREAKC: case GMA9_SIO_BREAKP:
        return 1;
    default:
        return 0;
    }
}

int gma9_decode_insn(const uint32_t *t, size_t avail, uint32_t version,
                     GMA9_DEC_INSN *out, char *err, size_t errlen)
{
    uint32_t tok, op, n, i, pos;
    int major = (int)GMA9_VERSION_MAJOR(version);

    memset(out, 0, sizeof(*out));
    if (avail < 1) {
        gma9_set_err(err, errlen, "shader ends without END token");
        return -1;
    }
    tok = t[0];
    op = tok & GMA9_SI_OPCODE_MASK;
    out->Opcode = op;

    if (op == GMA9_SIO_END) {
        out->NumTokens = 1;
        return 0;
    }
    if (op == GMA9_SIO_COMMENT) {
        n = (tok & GMA9_SI_COMMENTSIZE_MASK) >> GMA9_SI_COMMENTSIZE_SHIFT;
        if (n + 1 > avail) {
            gma9_set_err(err, errlen, "comment runs past end of shader");
            return -1;
        }
        out->NumTokens = n + 1;
        return 1;
    }
    if (tok & 0x80000000u) {
        gma9_set_err(err, errlen, "expected instruction token, got 0x%08x", (unsigned)tok);
        return -1;
    }

    out->Control = (tok & GMA9_SI_CONTROL_MASK) >> GMA9_SI_CONTROL_SHIFT;
    out->Coissue = (tok & GMA9_SI_COISSUE) ? 1 : 0;
    out->Predicated = (tok & GMA9_SI_PREDICATED) ? 1 : 0;

    /* number of parameter tokens */
    if (major >= 2) {
        n = (tok & GMA9_SI_INSTLENGTH_MASK) >> GMA9_SI_INSTLENGTH_SHIFT;
    } else if (op == GMA9_SIO_DEF) {
        n = 5;
    } else {
        n = 0;
        while (1 + n < avail && (t[1 + n] & 0x80000000u))
            n++;
    }
    if (1 + n > avail) {
        gma9_set_err(err, errlen, "instruction 0x%x runs past end of shader", (unsigned)op);
        return -1;
    }
    out->NumTokens = 1 + n;
    pos = 1;

    if (op == GMA9_SIO_DCL) {
        if (n < 2) {
            gma9_set_err(err, errlen, "dcl with %u tokens", (unsigned)n);
            return -1;
        }
        out->Dcl = t[1];
        out->HasDst = 1;
        out->Dst = t[2];
        return 1;
    }
    if (op == GMA9_SIO_DEF || op == GMA9_SIO_DEFI || op == GMA9_SIO_DEFB) {
        uint32_t want = (op == GMA9_SIO_DEFB) ? 2 : 5;
        if (n < want) {
            gma9_set_err(err, errlen, "def with %u tokens", (unsigned)n);
            return -1;
        }
        out->HasDst = 1;
        out->Dst = t[1];
        for (i = 1; i < want; i++)
            out->Imm[i - 1] = t[1 + i];
        return 1;
    }

    if (!op_has_no_dst(op) && n > 0) {
        out->HasDst = 1;
        out->Dst = t[pos++];
        if (major >= 3 && (out->Dst & GMA9_SP_RELATIVE)) {
            gma9_set_err(err, errlen, "relative destination addressing not supported");
            return -1;
        }
    }
    while (pos < 1 + n) {
        if (out->NumSrc >= 4) {
            gma9_set_err(err, errlen, "too many operands for opcode %u", (unsigned)op);
            return -1;
        }
        out->Src[out->NumSrc] = t[pos++];
        if (major >= 2 && (out->Src[out->NumSrc] & GMA9_SP_RELATIVE)) {
            if (pos >= 1 + n) {
                gma9_set_err(err, errlen, "missing relative address token");
                return -1;
            }
            out->SrcRel[out->NumSrc] = t[pos++];
            out->SrcHasRel[out->NumSrc] = 1;
        }
        out->NumSrc++;
    }
    return 1;
}
