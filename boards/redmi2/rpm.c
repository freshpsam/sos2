#include "wcn.h"
#include "wire.h"

/* The power controller's requests and answers (vendor rpm-smd.c), and the
 * lists of votes this processor sends it: resources are LDOs ("ldoa"),
 * switching regulators ("smpa"), clock buffers ("clka") and clocks ("clk0" to
 * "clk2"); keys are a regulator's software enable ("swen"), load in mA
 * ("ma"), microvolts ("uv") and voltage corner ("corn"), and a clock's enable
 * ("Enab") and rate ("KHz"). */
enum { TIMEOUT_US = 5000000 };

static int send(struct rpm *r, const struct rpm_vote *v, uint64_t now) {
    unsigned char packet[28 + 12 * 4] = {0};
    unsigned size = 28 + 12 * v->n;
    put32(packet, FOURCC("req"));
    put32(packet + 4, size - 8);
    put32(packet + 8, r->sequence + 1);
    put32(packet + 12, v->set);
    put32(packet + 16, v->type);
    put32(packet + 20, v->id);
    put32(packet + 24, 12 * v->n);
    for (unsigned i = 0; i < v->n; ++i) {
        unsigned char *p = packet + 28 + 12 * i;
        put32(p, v->keys[i][0]);
        put32(p + 4, 4);
        put32(p + 8, v->keys[i][1]);
    }
    return smd_send(&r->channel, packet, size, now);
}

/* The answer to the vote under way: 1 accepted, 0 not there yet, else -1. */
static int answer(struct rpm *r, uint64_t now) {
    unsigned char packet[256];
    unsigned size;
    int result = smd_receive(&r->channel, packet, sizeof(packet), &size, now);
    if (!result) return now >= r->answer_by ? -1 : 0;
    if (result < 0 || size < 20 || le32(packet) != FOURCC("req") || le32(packet + 4) != size - 8)
        return -1;
    bool have_id = false, rejected = false;
    uint32_t message_id = 0;
    for (unsigned offset = 8; offset < size;) {
        if (size - offset < 8) return -1;
        uint32_t key = le32(packet + offset), n = le32(packet + offset + 4);
        offset += 8;
        if (n > size - offset) return -1;
        if (key == FOURCC("msg#")) {
            if (n != 4 || have_id) return -1;
            have_id = true;
            message_id = le32(packet + offset);
        } else if (key == FOURCC("err")) rejected = true;
        else return -1; /* Unknown keys cannot establish success. */
        unsigned padded = (n + 3) & ~3u;
        if (padded > size - offset) return -1;
        offset += padded;
    }
    if (!have_id) return -1;
    /* The vendor dispatches by message ID and ignores replies without a
     * waiting request (including old/sleep-set ACKs). Keep a fixed deadline
     * and consume just one packet per poll so noise cannot stall the desktop. */
    if (message_id != r->sequence) return now >= r->answer_by ? -1 : 0;
    r->pending = false;
    return rejected ? -1 : 1;
}

static int failed(struct rpm *r, const char *why) {
    r->failed = true;
    r->error = why;
    return -1;
}

int rpm_send(struct rpm *r, const struct rpm_vote *votes, unsigned count, uint64_t now) {
    if (r->failed) return -1;
    if (r->pending) {
        int result = answer(r, now);
        if (result < 0) return failed(r, "RPM power/clock vote rejected");
        if (!result) return 0;
        ++r->next;
        r->room_by = 0;
    }
    int result = r->next == count;
    if (!result) {
        if (!r->room_by) r->room_by = now + TIMEOUT_US;
        if (now < r->room_by) {
            result = send(r, &votes[r->next], now);
            if (result < 0) return failed(r, "RPM power/clock transport failed");
            if (result) {
                ++r->sequence;
                r->pending = true;
                r->answer_by = now + TIMEOUT_US;
            }
            return 0;
        }
        r->error = "WCNSS power setup timed out";
        result = -1;
    }
    r->next = 0;
    r->room_by = 0;
    return result;
}

#define VOTE(set, type, id, key, value) {set, FOURCC(type), id, 1, {{FOURCC(key), value}}}
#define COUNT(list) (sizeof(list) / sizeof(*(list)))

int rpm_start_votes(struct rpm *r, uint64_t now) {
    static const struct rpm_vote votes[] = {
        /* CX's stock range includes corner 6. Retain that ceiling, also used
         * for MX, rather than lower an inherited shared APPS vote without a
         * system power broker (the WCNSS-only CX minimum would be 4). */
        VOTE(RPM_ACTIVE, "ldoa", 3, "corn", 6), /* MX */
        VOTE(RPM_ACTIVE, "ldoa", 3, "swen", 1),
        VOTE(RPM_ACTIVE, "smpa", 1, "corn", 6), /* CX */
        VOTE(RPM_ACTIVE, "smpa", 1, "swen", 1),
        /* Stock Pronto-v2 load votes use milliamps. L7 is shared by the
         * 10 mA IRIS XO and the 18 mA PAS proxy supply; retain both here. */
        VOTE(RPM_ACTIVE, "ldoa", 7, "uv\0", 1800000), /* PX/XO */
        VOTE(RPM_ACTIVE, "ldoa", 7, "ma\0", 28),
        VOTE(RPM_ACTIVE, "ldoa", 7, "swen", 1),
        VOTE(RPM_ACTIVE, "smpa", 3, "uv\0", 1300000), /* RFA */
        VOTE(RPM_ACTIVE, "smpa", 3, "ma\0", 100),
        VOTE(RPM_ACTIVE, "smpa", 3, "swen", 1),
        VOTE(RPM_ACTIVE, "ldoa", 9, "uv\0", 3300000), /* PA */
        VOTE(RPM_ACTIVE, "ldoa", 9, "ma\0", 515),
        VOTE(RPM_ACTIVE, "ldoa", 9, "swen", 1),
        VOTE(RPM_ACTIVE, "ldoa", 5, "uv\0", 1800000), /* DIG */
        VOTE(RPM_ACTIVE, "ldoa", 5, "ma\0", 10),
        VOTE(RPM_ACTIVE, "ldoa", 5, "swen", 1),
        VOTE(RPM_ACTIVE, "clk0", 0, "Enab", 1), /* XO source, distinct from its RF buffer */
        VOTE(RPM_ACTIVE, "clka", 5, "swen", 1), /* RF_CLK2, 19.2 MHz */
        /* Not Wi-Fi's: this processor's bus clocks, as Linux's clk-smd-rpm
         * hands them over at boot (clk_smd_rpm_handoff, then
         * clk_smd_rpm_enable_scaling). Until this processor enables the
         * RPM's clock scaling ("clk0" 2, "Enab"), the RPM ignores its
         * clock votes and brings the memory clock (BIMC) back from the
         * first deep sleep at 200 MHz instead of the boot chain's 800:
         * RAM then runs at a third of its speed. So PCNOC and SNOC
         * ("clk1" 0 and 1) at their highest level, the BIMC ("clk2" 0)
         * at 800 MHz or above (the RPM picks 1066), all in kHz, then
         * scaling on. The sleep set drops all three to 0 and enables
         * scaling there (below), so DDR still self-refreshes. This is the
         * one RPM channel, opened by Wi-Fi's start. */
        VOTE(RPM_ACTIVE, "clk1", 0, "KHz", 0x7fffffff),
        VOTE(RPM_ACTIVE, "clk1", 1, "KHz", 0x7fffffff),
        VOTE(RPM_ACTIVE, "clk2", 0, "KHz", 800000),
        VOTE(RPM_ACTIVE, "clk0", 2, "Enab", 1),
    };

    return rpm_send(r, votes, COUNT(votes), now);
}

/* Linux's qcom_wcnss.c drops the start's votes after the ready signal.
 * - The PA supply (L9) and RF_CLK2 serve only the radio: they turn off.
 * - S3 (which feeds L2, the RAM's supply) and L7 (the CPU PLL) are shared,
 *   and mainline Linux keeps them always on (msm8916-pm8916.dtsi): they
 *   stay enabled and lose only their load, so the power controller may pick
 *   a low-power mode;
 * - L5 (most digital I/O, with the eMMC's I/O and the radio's digital
 *   supply) keeps its load: low power could not carry the eMMC's bursts.
 *   Whole-chip sleep lowers it (rails.c).
 * - The core rails keep what the CPUs need above 800 MHz (cpu_clock.c), as
 *   the vendor's drivers vote it there (corners as sent, one below
 *   rpm-regulator-smd.h's): MX stays at SUPER_TURBO (6), the CPR's
 *   vdd-mx-corner-map for their TURBO corner, and CX goes down to NORMAL
 *   (4), the A53 PLL's digital supply above 1 GHz (clock-gcc-8916.c
 *   vdd_sr2_pll). The two are never below that once the CPUs could run
 *   above 800 MHz.
 * The XO source vote stays for the active set; the sleep set drops it, and
 * the core rails. */
int rpm_release_votes(struct rpm *r, uint64_t now) {
    static const struct rpm_vote votes[] = {
        VOTE(RPM_ACTIVE, "ldoa", 9, "ma\0", 0), /* PA */
        VOTE(RPM_ACTIVE, "ldoa", 9, "swen", 0),
        VOTE(RPM_ACTIVE, "clka", 5, "swen", 0), /* RF_CLK2 */
        VOTE(RPM_ACTIVE, "smpa", 3, "ma\0", 0), /* RFA: on */
        VOTE(RPM_ACTIVE, "ldoa", 7, "ma\0", 0), /* PX/XO: on */
        VOTE(RPM_ACTIVE, "smpa", 1, "corn", 4), /* CX: NORMAL */
    };

    return rpm_send(r, votes, COUNT(votes), now);
}

/* While the application processor sleeps with the RPM notified, the active
 * set holds unless a sleep set overrides it (rpm-smd-regulator.c): the kept
 * crystal vote would keep the crystal on. The sleep set drops it, and the
 * core rails' corner and enable, as the vendor's active-only votes do, and
 * the bus and memory clocks this processor holds awake, so DDR can
 * self-refresh, with the RPM's clock scaling on for this set too. */
int rpm_sleep_votes(struct rpm *r, uint64_t now) {
    static const struct rpm_vote votes[] = {
        VOTE(RPM_SLEEP, "clk0", 0, "Enab", 0), /* XO source */
        VOTE(RPM_SLEEP, "smpa", 1, "corn", 0), /* CX */
        VOTE(RPM_SLEEP, "smpa", 1, "swen", 0),
        VOTE(RPM_SLEEP, "ldoa", 3, "corn", 0), /* MX */
        VOTE(RPM_SLEEP, "ldoa", 3, "swen", 0),
        VOTE(RPM_SLEEP, "clk1", 0, "KHz", 0), /* PCNOC */
        VOTE(RPM_SLEEP, "clk1", 1, "KHz", 0), /* SNOC */
        VOTE(RPM_SLEEP, "clk2", 0, "KHz", 0), /* BIMC */
        VOTE(RPM_SLEEP, "clk0", 2, "Enab", 1), /* clock scaling on */
    };

    return rpm_send(r, votes, COUNT(votes), now);
}
