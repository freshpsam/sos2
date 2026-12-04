#ifdef SOS2_GPU_ADRENO
#include "adreno_check.h"
#include "adreno.h"

/* What Mesa's freedreno emits for an A3xx (src/gallium/drivers/freedreno,
 * a3xx/ and the shared code, release builds) and nothing else. A packet the
 * command processor would frame differently from its header is the way past
 * any checker, so every allowed form is held to the length its own fields
 * imply, and its spare bits to zero.
 *
 * Type 0 writes count registers from a base (bits 14:0; bit 15, one register
 * for all, is refused); type 2 is a one-word filler; type 3 has its opcode in
 * bits 15:8 and nothing in 7:0 (the predicate bit among them). Type 1 is
 * refused.
 *
 * Registers: the pipeline's context state (0x2000-0x23ff, GRAS, RB, PC, HLSQ,
 * VFD, VPC, SP, TPL1, but not the VGT's draw and event initiators) and the
 * few others freedreno writes: performance counter enables and selects,
 * CP_SCRATCH_REG4 (the query base, HW_QUERY_BASE_REG), the binning pipes
 * (VSC), the user clip planes, the framebuffer size, the UCHE invalidate and
 * three unknowns it sets. Never the RBBM, the CP's own registers, CP_PROTECT,
 * VBIF (but its counter enable) or the SMMU behind 0x4000. The kernel's
 * completion mark, CP_SCRATCH_REG7, is not writable either. Tile memory
 * (GMEM) is the kernel's to wipe between pages (gpu_adreno.c); its base,
 * RB_GMEM_BASE_ADDR, is not writable. */

enum { RB_SAMPLE_COUNT_ADDR = 0x2111 };

static bool register_allowed(uint32_t r) {
    /* The context state but the VGT initiators (0x21f0-0x21ff), whose writes
     * would start draws and events no type-3 check saw; freedreno uses none. */
    if (r >= 0x2000 && r < 0x2400) return r < 0x21f0 || r > 0x21ff;
    switch (r) {
        case 0x0080:                   /* RBBM_PERFCTR_CTL */
        case A3XX_SCRATCH_REG4:        /* HW_QUERY_BASE_REG */
        case 0x0c01: case 0x0c02:      /* VSC_BIN_SIZE, VSC_SIZE_ADDRESS */
        case 0x0c3c: case 0x0c3d:      /* VSC_BIN_CONTROL, UNKNOWN_0C3D */
        case 0x0c81:                   /* GRAS_TSE_DEBUG_ECO */
        case 0x0ce0:                   /* RB_FRAME_BUFFER_DIMENSION */
        case 0x0e00:                   /* HLSQ_PERFCOUNTER0_SELECT */
        case 0x0e43: case 0x0e44:      /* UNKNOWN_0E43, VFD_PERFCOUNTER0_SELECT */
        case A3XX_UCHE_CACHE_INVALIDATE0:
        case A3XX_UCHE_CACHE_INVALIDATE0 + 1:
        case 0x0ee0: case 0x0f03:      /* UNKNOWN_0EE0, UNKNOWN_0F03 */
        case 0x3070:                   /* VBIF_PERF_CNT_EN */
            return true;
        default:
            /* VSC_PIPE[8] (config, data address, length) and the six
             * GRAS_CL_USER_PLANEs (four words each). */
            return (r >= 0x0c06 && r < 0x0c06 + 3 * 8) || (r >= 0x0ca0 && r < 0x0ca0 + 4 * 6);
    }
}

/* A direct CP_LOAD_STATE's words per unit, by block and type, or 0 where
 * freedreno loads only from memory (shader code) or never. */
static uint32_t unit_words(uint32_t block, uint32_t type) {
    switch (block) {
        case SB_VERT_TEX:
        case SB_FRAG_TEX: return type == ST_SHADER ? 2 : 4;
        case SB_VERT_MIPADDR:
        case SB_FRAG_MIPADDR: return type == ST_CONSTANTS ? 1 : 0;
        case SB_VERT_SHADER:
        case SB_FRAG_SHADER: return type == ST_CONSTANTS ? 2 : 0;
        default: return 0;
    }
}

static bool load_state(const uint32_t *p, uint32_t count) {
    if (count < 2) return false;
    uint32_t source = (p[0] >> 16) & 7, block = (p[0] >> 19) & 7, units = p[0] >> 22,
             type = p[1] & 3;
    if (type > ST_CONSTANTS || block == 5 || block == 7) return false;
    if (source == SS_INDIRECT) return count == 2;
    if (source != SS_DIRECT || (p[1] & ~3u)) return false;
    uint32_t per = unit_words(block, type);
    return per && units && count - 2 == per * units;
}

/* The draw initiator: its source select (bits 7:6) and index size (bit 11,
 * with bit 13 its high bit). */
static bool draw(uint32_t opcode, const uint32_t *p, uint32_t count) {
    if (count < 3) return false;
    uint32_t source = (p[1] >> 6) & 3;
    if (opcode == CP_DRAW_INDX) return (count == 3 && source == 2) || (count == 5 && source == 0);
    /* Immediate 32-bit indices, one word each, as fd3_gmem.c draws rectangles. */
    bool word_indices = (p[1] & (1u << 11)) && !(p[1] & (1u << 13));
    return source == 1 && word_indices && p[2] && p[2] <= 64 && count == 3 + p[2];
}

static bool packet(uint32_t opcode, const uint32_t *p, uint32_t count, uint32_t at, bool nested,
                   struct adreno_call *calls, unsigned max, unsigned *n) {
    switch (opcode) {
        case CP_NOP: return true;
        case CP_WAIT_FOR_IDLE:
        case CP_INVALIDATE_STATE: return count == 1;
        case CP_EVENT_WRITE:
            /* CACHE_FLUSH, HLSQ_FLUSH, ZPASS_DONE; and CACHE_FLUSH_TS with
             * its address and value, freedreno's own fence at the end of a
             * submission (fd_pipe_emit_fence), written through the SMMU. */
            if (count == 1) return p[0] == CACHE_FLUSH || p[0] == HLSQ_FLUSH || p[0] == ZPASS_DONE;
            return count == 3 && p[0] == CACHE_FLUSH_TS;
        case CP_MEM_WRITE: return count >= 2;
        case CP_SET_BIN_DATA: return count == 2;
        case CP_SET_BIN: return count == 3;
        case CP_LOAD_STATE: return load_state(p, count);
        case CP_DRAW_INDX:
        case CP_DRAW_INDX_2: return draw(opcode, p, count);
        case CP_SET_CONSTANT:
            /* fd3_query.c's sample counter address: RB_SAMPLE_COUNT_ADDR set
             * to an offset plus the query base register's value. */
            return count == 3 &&
                   p[0] == (0x80000000u | (4u << 16) | (RB_SAMPLE_COUNT_ADDR - 0x2000)) &&
                   p[1] == A3XX_SCRATCH_REG4;
        case CP_INDIRECT_BUFFER_PFD:
        case CP_INDIRECT_BUFFER_PFE:
            if (nested || count != 2 || (p[0] & 3) || !p[1] || p[1] >> 20 || *n == max)
                return false;
            calls[(*n)++] = (struct adreno_call){at, p[0], p[1]};
            return true;
        default: return false;
    }
}

bool adreno_check(const uint32_t *words, uint32_t dwords, bool nested, struct adreno_call *calls,
                  unsigned max, unsigned *count) {
    unsigned n = 0;
    *count = 0;
    for (uint32_t i = 0, size; i < dwords; i += 1 + size) {
        uint32_t header = words[i];
        switch (header >> 30) {
            case 0: {
                uint32_t base = header & 0x7fff;
                size = ((header >> 16) & 0x3fff) + 1;
                if ((header & 0x8000) || size > dwords - i - 1) return false;
                for (uint32_t k = 0; k < size; ++k)
                    if (!register_allowed(base + k)) return false;
                break;
            }
            case 2:
                size = 0;
                if (header != 0x80000000u) return false;
                break;
            case 3:
                size = ((header >> 16) & 0x3fff) + 1;
                if ((header & 0xff) || size > dwords - i - 1 ||
                    !packet((header >> 8) & 0xff, words + i + 1, size, i + 1, nested, calls, max,
                            &n))
                    return false;
                break;
            default: return false;
        }
    }
    *count = n;
    return true;
}
#endif
