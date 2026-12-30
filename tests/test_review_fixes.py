#!/usr/bin/env python3
"""Host regressions using the actual driver functions with mocked I/O."""
import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]


def function(source, signature):
    start = source.index(signature)
    return source[start:source.index('\n}', start) + 2]


def run_c(source):
    with tempfile.TemporaryDirectory(prefix='en75xx-test-') as tmp:
        binary = pathlib.Path(tmp) / 'test'
        subprocess.run(['cc', '-Wall', '-Werror', '-funsigned-char', '-pthread', '-x', 'c', '-',
                        '-o', str(binary)], input=source, text=True, check=True)
        subprocess.run([str(binary)], check=True, timeout=5)


class ReviewFixes(unittest.TestCase):
    def test_linefeed_errors_and_cadence_dual_channel(self):
        source = (ROOT / 'src/en75xx_slic_si3219x.c').read_text()
        harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
typedef unsigned char u8;
#define PROSLIC_LF_OPEN 0
#define PROSLIC_LF_FWD_ACTIVE 1
#define PROSLIC_LF_FWD_OHT 2
#define PROSLIC_LF_RINGING 4
#define PROSLIC_LF_REV_ACTIVE 5
#define PROSLIC_LF_REV_OHT 6
#define PROSLIC_REG_IRQ3 20
#define PROSLIC_REG_IRQEN1 22
#define PROSLIC_REG_LINEFEED 30
#define PROSLIC_REG_AUTORD 80
#define PROSLIC_IRQEN1_VBAT 0x80
#define PROSLIC_AUTORD_TRACK_EN 0x04
#define PROSLIC_FAULT_SPI (1U << 0)
#define PROSLIC_FAULT_POWER_ALARM (1U << 1)
#define PROSLIC_FAULT_THERMAL (1U << 2)
#define BIT(nr) (1UL << (nr))
typedef unsigned int u32;
#define PROSLIC_REV_A 2
#define PROSLIC_17X_REV_B 1
#define PROSLIC_17X_REV_C 2
#define PROSLIC_26X_REV_C 3
#define PROSLIC_28X_REV_A 3
enum en75xx_voice_linefeed {
    EN75XX_VOICE_LINEFEED_OPEN = 0,
    EN75XX_VOICE_LINEFEED_STANDBY = 1,
    EN75XX_VOICE_LINEFEED_ACTIVE = 2,
    EN75XX_VOICE_LINEFEED_REVERSE = 3,
    EN75XX_VOICE_LINEFEED_OHT = 4,
    EN75XX_VOICE_LINEFEED_REV_OHT = 5,
};
enum proslic_family {
    PROSLIC_FAMILY_SI3219X = 0,
    PROSLIC_FAMILY_SI3218X = 1,
    PROSLIC_FAMILY_SI3217X = 2,
    PROSLIC_FAMILY_SI3226X = 3,
    PROSLIC_FAMILY_SI3228X = 4,
};
struct work_struct { int unused; };
struct en75xx_si3219x {
    struct { int dev; } *spi;
    struct { struct { u8 irqen1; } general; } cfg;
};
struct en75xx_proslic_chan {
    struct work_struct ring_work;
    struct en75xx_si3219x *slic;
    u8 hw_chan;
    int linefeed_lock;
    u32 fault_flags;
    bool ring_enabled, ring_phase;
    unsigned int ring_on_ms, ring_off_ms;
};
static u8 regs[2][256];
static int operation, fail_at, queued, delay_ms;
#define mutex_lock(lock) ((void)(lock))
#define mutex_unlock(lock) ((void)(lock))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x,v) ((x) = (v))
#define to_delayed_work(w) (w)
#define container_of(w,t,m) ((t *)(w))
#define dev_warn_ratelimited(...) ((void)0)
#define system_wq 0
#define msecs_to_jiffies(ms) (ms)
#define max_t(t,a,b) ((t)(a) > (t)(b) ? (a) : (b))
#define cancel_delayed_work_sync(w) (queued = 0)
#define mod_delayed_work(q,w,ms) (queued++, delay_ms = (ms))
static int si3219x_read_reg_checked(struct en75xx_si3219x *s, u8 ch, u8 reg)
{ return ++operation == fail_at ? -EIO : regs[ch][reg]; }
static int si3219x_write_reg(struct en75xx_si3219x *s, u8 ch, u8 reg, u8 val)
{ if (++operation == fail_at) return -EIO; regs[ch][reg] = val; return 0; }
static void reset(u8 ch, int lf, int failure)
{
    regs[ch][PROSLIC_REG_LINEFEED] = lf;
    regs[ch][PROSLIC_REG_AUTORD] = 0x2f;
    regs[ch][PROSLIC_REG_IRQEN1] = 0x80;
    fail_at = failure; operation = queued = delay_ms = 0;
}
'''
        for signature in ('static int si3219x_set_linefeed(',
                          'static int en75xx_si3219x_set_linefeed(',
                          'static void en75xx_si3219x_ring_work(',
                          'static int en75xx_si3219x_ring(',
                          'static int en75xx_si3219x_get_faults(',
                          'static const char *proslic_decode_part(',
                          'static char proslic_rev_letter('):
            harness += '\n' + function(source, signature)
        harness += r'''
int main(void)
{
    struct en75xx_si3219x dev = { .cfg = { .general = { .irqen1 = 0x80 } } };
    struct en75xx_proslic_chan c0 = { .slic = &dev, .hw_chan = 0 };
    struct en75xx_proslic_chan c1 = { .slic = &dev, .hw_chan = 1 };
    int i;

    reset(0, PROSLIC_LF_FWD_ACTIVE, 0);
    reset(1, PROSLIC_LF_FWD_ACTIVE, 0);
    assert(en75xx_si3219x_ring(&c0, true, 1000, 4000) == 0);
    assert(c0.ring_enabled && c0.ring_phase && queued == 1 && delay_ms == 1000);
    assert(regs[0][PROSLIC_REG_LINEFEED] == PROSLIC_LF_RINGING);
    assert(regs[1][PROSLIC_REG_LINEFEED] == PROSLIC_LF_FWD_ACTIVE);
    assert(!(regs[0][PROSLIC_REG_IRQEN1] & 0x80));
    assert(regs[1][PROSLIC_REG_IRQEN1] == 0x80);

    /* Dual-channel independence: ring ch1 while ch0 is OHT. */
    assert(en75xx_si3219x_set_linefeed(&c0, EN75XX_VOICE_LINEFEED_OHT) == 0);
    assert(en75xx_si3219x_ring(&c1, true, 0, 0) == 0);
    assert(regs[0][PROSLIC_REG_LINEFEED] == PROSLIC_LF_FWD_OHT);
    assert(regs[1][PROSLIC_REG_LINEFEED] == PROSLIC_LF_RINGING);
    assert(!c1.ring_enabled && c1.ring_phase && queued == 0);

    /* Continuous ringing: on_ms==0 && off_ms==0 starts ringing with no timer. */
    reset(0, PROSLIC_LF_FWD_ACTIVE, 0);
    assert(en75xx_si3219x_ring(&c0, true, 0, 0) == 0);
    assert(!c0.ring_enabled && c0.ring_phase && queued == 0);
    assert(regs[0][PROSLIC_REG_LINEFEED] == PROSLIC_LF_RINGING);

    /* OHT and REV_OHT linefeed states. */
    reset(0, PROSLIC_LF_FWD_ACTIVE, 0);
    assert(en75xx_si3219x_set_linefeed(&c0, EN75XX_VOICE_LINEFEED_OHT) == 0);
    assert(regs[0][PROSLIC_REG_LINEFEED] == PROSLIC_LF_FWD_OHT);
    assert(en75xx_si3219x_set_linefeed(&c0, EN75XX_VOICE_LINEFEED_REV_OHT) == 0);
    assert(regs[0][PROSLIC_REG_LINEFEED] == PROSLIC_LF_REV_OHT);

    for (i = 1; i <= 4; i++) {
        reset(0, PROSLIC_LF_FWD_ACTIVE, i);
        assert(en75xx_si3219x_ring(&c0, true, 1000, 4000) < 0);
        assert(!c0.ring_enabled && !queued);
    }
    for (i = 1; i <= 6; i++) {
        reset(0, PROSLIC_LF_RINGING, i);
        assert(en75xx_si3219x_ring(&c0, false, 0, 0) < 0);
        assert(!c0.ring_enabled && !queued);
    }
    reset(0, PROSLIC_LF_RINGING, 0);
    assert(en75xx_si3219x_ring(&c0, false, 0, 0) == 0);
    assert(!c0.ring_phase && regs[0][PROSLIC_REG_LINEFEED] == PROSLIC_LF_FWD_ACTIVE);
    assert(regs[0][PROSLIC_REG_AUTORD] == 0x2f && regs[0][PROSLIC_REG_IRQEN1] == 0x80);
    reset(0, PROSLIC_LF_RINGING, 0);
    assert(en75xx_si3219x_ring(&c0, true, 1000, 4000) == 0);
    assert(c0.ring_phase && delay_ms == 1000); /* already ringing is success */
    reset(0, 0x41, 0);
    regs[0][PROSLIC_REG_IRQEN1] = 0;
    assert(si3219x_set_linefeed(&c0, PROSLIC_LF_FWD_ACTIVE) == -EAGAIN);
    assert(regs[0][PROSLIC_REG_AUTORD] == 0x2f && regs[0][PROSLIC_REG_IRQEN1] == 0);
    reset(0, PROSLIC_LF_FWD_ACTIVE, 4);
    c0.ring_enabled = true; c0.ring_phase = false;
    en75xx_si3219x_ring_work(&c0.ring_work);
    assert(!c0.ring_phase && delay_ms == 20);
    fail_at = 0;
    en75xx_si3219x_ring_work(&c0.ring_work);
    assert(c0.ring_phase && delay_ms == 1000);
    c0.ring_enabled = false; queued = 0;
    en75xx_si3219x_ring_work(&c0.ring_work);
    assert(!queued);

    /* A board configuration with the VBAT interrupt disabled. */
    dev.cfg.general.irqen1 = 0;
    reset(0, PROSLIC_LF_FWD_ACTIVE, 0);
    assert(si3219x_set_linefeed(&c0, PROSLIC_LF_RINGING) == 0);
    assert(operation == 2 && regs[0][PROSLIC_REG_IRQEN1] == 0x80);

    /* Chip ID & revision letter decoding across all 5 families. */
    assert(!strcmp(proslic_decode_part(PROSLIC_FAMILY_SI3217X, 4, PROSLIC_17X_REV_B), "Si32176"));
    assert(!strcmp(proslic_decode_part(PROSLIC_FAMILY_SI3217X, 6, PROSLIC_17X_REV_B), "Si32178"));
    assert(!strcmp(proslic_decode_part(PROSLIC_FAMILY_SI3217X, 6, PROSLIC_17X_REV_C), "Si32174"));
    assert(!strcmp(proslic_decode_part(PROSLIC_FAMILY_SI3218X, 4, PROSLIC_REV_A), "Si32184"));
    assert(!strcmp(proslic_decode_part(PROSLIC_FAMILY_SI3219X, 5, PROSLIC_REV_A), "Si32192"));
    assert(!strcmp(proslic_decode_part(PROSLIC_FAMILY_SI3226X, 0, PROSLIC_26X_REV_C), "Si32260"));
    assert(!strcmp(proslic_decode_part(PROSLIC_FAMILY_SI3226X, 8, PROSLIC_26X_REV_C), "Si32266"));
    assert(!strcmp(proslic_decode_part(PROSLIC_FAMILY_SI3228X, 0xb, PROSLIC_28X_REV_A), "Si32284"));
    assert(proslic_decode_part(PROSLIC_FAMILY_SI3228X, 4, PROSLIC_28X_REV_A) == NULL);

    assert(proslic_rev_letter(PROSLIC_FAMILY_SI3217X, 1) == 'B');
    assert(proslic_rev_letter(PROSLIC_FAMILY_SI3217X, 2) == 'C');
    assert(proslic_rev_letter(PROSLIC_FAMILY_SI3218X, 2) == 'A');
    assert(proslic_rev_letter(PROSLIC_FAMILY_SI3219X, 2) == 'A');
    assert(proslic_rev_letter(PROSLIC_FAMILY_SI3226X, 3) == 'C');
    assert(proslic_rev_letter(PROSLIC_FAMILY_SI3228X, 3) == 'A');

    /* IRQ3 fault bit mapping: bit 1 = THERMAL, bits 0/2..5 (0x3d) = POWER_ALARM, bit 6 = DSP. */
    {
        u32 faults = 0;
        const u8 power_bits[] = { 0, 2, 3, 4, 5 };

        c0.fault_flags = 0;
        reset(0, PROSLIC_LF_FWD_ACTIVE, 0);
        regs[0][PROSLIC_REG_IRQ3] = BIT(1);
        assert(en75xx_si3219x_get_faults(&c0, &faults) == 0);
        assert(faults == PROSLIC_FAULT_THERMAL);

        regs[0][PROSLIC_REG_IRQ3] = BIT(6);
        assert(en75xx_si3219x_get_faults(&c0, &faults) == 0);
        assert(faults == 0);

        regs[0][PROSLIC_REG_IRQ3] = BIT(7);
        assert(en75xx_si3219x_get_faults(&c0, &faults) == 0);
        assert(faults == 0);

        for (i = 0; i < (int)(sizeof(power_bits) / sizeof(power_bits[0])); i++) {
            regs[0][PROSLIC_REG_IRQ3] = BIT(power_bits[i]);
            assert(en75xx_si3219x_get_faults(&c0, &faults) == 0);
            assert(faults == PROSLIC_FAULT_POWER_ALARM);
        }

        regs[0][PROSLIC_REG_IRQ3] = 0x3d | BIT(1);
        assert(en75xx_si3219x_get_faults(&c0, &faults) == 0);
        assert(faults == (PROSLIC_FAULT_POWER_ALARM | PROSLIC_FAULT_THERMAL));

        reset(0, PROSLIC_LF_FWD_ACTIVE, 1);
        assert(en75xx_si3219x_get_faults(&c0, &faults) == 0);
        assert(faults == PROSLIC_FAULT_SPI);
    }
    return 0;
}
'''
        run_c(harness)


if __name__ == '__main__':
    unittest.main()
