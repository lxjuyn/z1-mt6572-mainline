#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compile production MT6572 thermal calibration and read callbacks on the host.

The C functions, structures, sensor tables and constants are extracted verbatim.
Only nvmem, MMIO and thermal/device services are mocked. Synthetic efuses test
software behavior; they do not establish the board's calibration or temperature.
No kernel build, device access, formula change or thermal-policy change occurs.
"""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[4]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--source", type=Path,
                    default=ROOT / "drivers/thermal/mediatek/auxadc_thermal.c")
parser.add_argument("--emit", type=Path, help="retain the generated host C harness")
args = parser.parse_args()
source = args.source.read_text()


def block(marker, semicolon=False):
    start = source.index(marker)
    opening = source.index("{", start)
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end] + (";" if semicolon else "")


constants = "\n".join(line for line in source.splitlines()
                      if line.startswith("#define "))
invalid = re.search(r"^#define THERMAL_TEMP_INVALID\s+.+$",
                    (ROOT / "include/linux/thermal.h").read_text(), re.M).group()
declarations = "\n".join(block(marker, True) for marker in (
    "enum {\n\tVTS1,", "enum mtk_thermal_version {",
    "struct thermal_bank_cfg {", "struct mtk_thermal_bank {",
    "struct mtk_thermal_data {", "struct mtk_thermal {",
    "static const int mt6572_bank_data[", "static const int mt6572_msr[",
    "static const int mt6572_adcpnp[", "static const int mt6572_mux_values[",
    "static const int mt6572_tc_offset[", "static const int mt6572_vts_index[",
    "static const struct mtk_thermal_data mt6572_thermal_data =",
))
functions = "\n\n".join(block(marker) for marker in (
    "static bool mtk_thermal_temp_is_valid(",
    "static int raw_to_mcelsius_v1_5(",
    "static int raw_to_mcelsius_mt6572(",
    "static void mtk_thermal_get_bank(", "static void mtk_thermal_put_bank(",
    "static int mtk_thermal_bank_temperature(", "static int mtk_read_temp(",
    "static int mtk_thermal_extract_efuse_v1(",
    "static int mtk_thermal_extract_efuse_mt6572(",
    "static int mtk_thermal_extract_efuse_v1_5(",
    "static int mtk_thermal_extract_efuse_v2(",
    "static int mtk_thermal_extract_efuse_v3(",
    "static int mtk_thermal_get_calibration_data(",
))
# Exercise the production probe's conversion selection, not a test-only choice.
selection_start = source.index("\tif (mt->conf->version == MTK_THERMAL_V1)\n"
                               "\t\tmt->raw_to_mcelsius =")
selection_end = source.index("\n\n", selection_start)
selection = source[selection_start:selection_end]
extra_conversions = "\n".join(block("static int " + name + "(")
                                for name in ("raw_to_mcelsius_v1",
                                             "raw_to_mcelsius_v2",
                                             "raw_to_mcelsius_v3"))

preamble = r'''
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef int32_t s32;
typedef uint32_t u32;
#define __iomem
#define BIT(n) (1U << (n))
#define GENMASK(h, l) ((~0U << (l)) & (~0U >> (31 - (h))))
#define EPROBE_DEFER 517
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define PTR_ERR(p) ((long)(intptr_t)(p))
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define dev_warn(dev, ...) ((void)(dev))
#define dev_info(dev, ...) ((void)(dev))
#define kfree(p) free(p)
struct device { int unused; };
struct mutex { int held; };
struct nvmem_cell { int unused; };
struct thermal_zone_device { void *priv; };
#define thermal_zone_device_priv(tz) ((tz)->priv)
static struct nvmem_cell fake_cell;
static int get_error, read_error;
static size_t fuse_len = 8;
static u32 fuses[3];
static unsigned int reads, writes;
static void mutex_lock(struct mutex *m) { assert(!m->held); m->held = 1; }
static void mutex_unlock(struct mutex *m) { assert(m->held); m->held = 0; }
static u32 readl(const void *p) { ++reads; return *(const u32 *)p; }
static void writel(u32 value, void *p) { ++writes; *(u32 *)p = value; }
static struct nvmem_cell *nvmem_cell_get(struct device *dev, const char *name)
{
    (void)dev; assert(!strcmp(name, "calibration-data"));
    return get_error ? ERR_PTR(get_error) : &fake_cell;
}
static void *nvmem_cell_read(struct nvmem_cell *cell, size_t *len)
{
    assert(cell == &fake_cell);
    *len = fuse_len;
    if (read_error) return ERR_PTR(read_error);
    void *buf = malloc(fuse_len);
    assert(buf); memcpy(buf, fuses, fuse_len);
    return buf;
}
static void nvmem_cell_put(struct nvmem_cell *cell) { assert(cell == &fake_cell); }
'''

tests = r'''
static void choose_converter(struct mtk_thermal *mt)
{
CONVERTER_SELECTION
}
static struct mtk_thermal fresh(void)
{
    struct mtk_thermal mt = { .conf = &mt6572_thermal_data };
    get_error = -ENOENT; read_error = 0; fuse_len = 8;
    assert(mtk_thermal_get_calibration_data(NULL, &mt) == 0);
    choose_converter(&mt);
    return mt;
}
static void check_defaults(const struct mtk_thermal *mt)
{
    assert(mt->adc_ge == 512 && mt->adc_oe == 512 && mt->degc_cali == 40);
    assert(mt->o_slope == 0 && mt->o_slope_sign == 0);
    assert(mt->vts[VTS1] == 260 && mt->vts[VTSABB] == 260);
}
static u32 cal0(unsigned int ts1, unsigned int abb, unsigned int degc,
                unsigned int slope, unsigned int sign, unsigned int id)
{
    return (slope << 26) | (sign << 25) | (ts1 << 16) |
           (degc << 10) | (id << 9) | abb;
}
static u32 cal1(unsigned int ver, unsigned int ge, unsigned int oe, bool valid)
{
    return ge | (ver << 10) | (oe << (ver == 0 ? 16 : 14)) |
           (valid ? BIT(ver == 0 ? 31 : 24) : 0);
}
static void check_rejected(u32 word1)
{
    struct mtk_thermal mt = fresh(), before = mt;
    u32 buf[] = { cal0(291, 333, 47, 19, 1, 1), word1 };
    assert(mtk_thermal_extract_efuse_mt6572(&mt, buf) == -EINVAL);
    assert(!memcmp(&mt, &before, sizeof(mt)));
    get_error = 0; memcpy(fuses, buf, sizeof(buf));
    assert(mtk_thermal_get_calibration_data(NULL, &mt) == 0);
    check_defaults(&mt);
    assert(mt.raw_to_mcelsius(&mt, MT6572_TSABB, 3500) == 34600);
}
static void test_efuses(void)
{
    check_rejected(0); /* unprogrammed version 0 */
    check_rejected(cal1(0, 523, 511, false));
    check_rejected(cal1(1, 523, 511, false));
    /* A version-1 bit31 must not substitute for its bit24 valid flag. */
    check_rejected(cal1(1, 523, 511, false) | BIT(31));
    for (unsigned int ver = 2; ver < 16; ++ver)
        check_rejected(cal1(ver, 731, 811, true) | BIT(31));
    for (unsigned int ver = 0; ver <= 1; ++ver) {
        for (unsigned int id = 0; id <= 1; ++id) {
            for (unsigned int sign = 0; sign <= 1; ++sign) {
                unsigned int slopes[] = { 0, 9, 63 };
                for (unsigned int i = 0; i < 3; ++i) {
                    struct mtk_thermal mt = fresh();
                    u32 buf[] = { cal0(250, 320, 42, slopes[i], sign, id),
                                  cal1(ver, 523, 511, true) };
                    assert(mtk_thermal_extract_efuse_mt6572(&mt, buf) == 0);
                    assert(mt.adc_ge == 523 && mt.adc_oe == 511);
                    assert(mt.vts[VTS1] == 250 && mt.vts[VTSABB] == 320);
                    assert(mt.degc_cali == 42);
                    /* Preserve current slope semantics; not a BSP validation. */
                    int expected = id && sign ? -(int)slopes[i] : (int)slopes[i];
                    assert(mt.o_slope == expected && mt.o_slope_sign == 0);
                }
            }
        }
        /* Full nvmem path, including version-1 valid with bit31 clear. */
        struct mtk_thermal mt = fresh();
        get_error = 0;
        fuses[0] = cal0(260, 320, 40, 0, 0, 0);
        fuses[1] = cal1(ver, 512, 512, true);
        assert(mtk_thermal_get_calibration_data(NULL, &mt) == 0);
        assert(mt.raw_to_mcelsius(&mt, MT6572_TS1, 3500) == 34600);
        assert(mt.raw_to_mcelsius(&mt, MT6572_TSABB, 3500) == 42500);
    }
    puts("PASS efuse v0/v1 validity, 14 unknown versions, atomic fallback, ID/slope preservation");
}
static void test_defaults(void)
{
    struct mtk_thermal mt = fresh();
    check_defaults(&mt);
    assert(mt.raw_to_mcelsius(&mt, MT6572_TS1, 3500) == 34600);
    assert(mt.raw_to_mcelsius(&mt, MT6572_TSABB, 3500) == 34600);
    get_error = -EPROBE_DEFER;
    assert(mtk_thermal_get_calibration_data(NULL, &mt) == -EPROBE_DEFER);
    check_defaults(&mt);
    get_error = -EIO;
    assert(mtk_thermal_get_calibration_data(NULL, &mt) == 0);
    check_defaults(&mt);
    get_error = 0; read_error = -EIO;
    assert(mtk_thermal_get_calibration_data(NULL, &mt) == -EIO);
    check_defaults(&mt);
    read_error = 0; fuse_len = 4;
    assert(mtk_thermal_get_calibration_data(NULL, &mt) == -EINVAL);
    check_defaults(&mt);
    /* The calibration slot must never become the hardware mux/register index. */
    assert(mt.conf->bank_data[0].sensors[1] == MT6572_TSABB);
    assert(mt.conf->sensor_mux_values[MT6572_TSABB] == 1);
    assert(mt.conf->msr[1] == TEMP_MSR1 && mt.conf->adcpnp[1] == TEMP_ADCPNP1);
    puts("PASS absent/error/short nvmem defaults and separate physical/ABB calibration indexes");
}
static void test_samples(void)
{
    struct mtk_thermal mt = fresh();
    u32 mmio[0x404 / sizeof(u32)] = {0};
    struct mtk_thermal_bank bank = { .mt = &mt, .id = 0 };
    struct thermal_zone_device tz = { .priv = &bank };
    int temp = 12345;
    mt.thermal_base = mmio;
    assert(mt.raw_to_mcelsius(&mt, MT6572_TS1, 0) == THERMAL_TEMP_INVALID);
    assert(mt.raw_to_mcelsius(&mt, MT6572_TSABB, 0x1000) == THERMAL_TEMP_INVALID);
    assert(mtk_thermal_bank_temperature(&bank) == THERMAL_TEMP_INVALID);
    assert(mtk_read_temp(&tz, &temp) == -EAGAIN && temp == 12345);
    mmio[TEMP_MSR0 / 4] = 3500;
    assert(mtk_read_temp(&tz, &temp) == 0 && temp == 34600);
    mt.vts[VTSABB] = 320; mmio[TEMP_MSR1 / 4] = 3500;
    assert(mtk_read_temp(&tz, &temp) == 0 && temp == 42500);
    mmio[TEMP_MSR0 / 4] = 0;
    assert(mtk_read_temp(&tz, &temp) == 0 && temp == 42500);
    /* Invalid warm-up/out-of-range readings also propagate as retry. */
    mmio[TEMP_MSR0 / 4] = 1; mmio[TEMP_MSR1 / 4] = 1;
    assert(mtk_read_temp(&tz, &temp) == -EAGAIN && temp == 42500);
    mmio[TEMP_MSR1 / 4] = 0;
    bool zero_celsius = false;
    for (int raw = 1; raw < 4096; ++raw) {
        if (mt.raw_to_mcelsius(&mt, MT6572_TS1, raw) != 0) continue;
        zero_celsius = true; mmio[TEMP_MSR0 / 4] = raw;
        assert(mtk_read_temp(&tz, &temp) == 0 && temp == 0);
    }
    assert(zero_celsius && reads > 0 && writes == 0);
    puts("PASS raw-zero invalid, mixed samples, maximum, all-invalid retry, real zero-C reading");
}
static void test_other_soc_unchanged(void)
{
    struct mtk_thermal_data conf = mt6572_thermal_data;
    struct mtk_thermal mt = { .conf = &conf };
    u32 mmio[0x404 / sizeof(u32)] = {0};
    struct mtk_thermal_bank bank = { .mt = &mt, .id = 0 };
    struct thermal_zone_device tz = { .priv = &bank };
    int temp;
    conf.version = MTK_THERMAL_V1_5;
    get_error = -ENOENT;
    assert(mtk_thermal_get_calibration_data(NULL, &mt) == 0);
    assert(mt.vts[0] == 260 && mt.vts[1] == 260 && mt.vts[VTSABB] == 0);
    choose_converter(&mt);
    assert(mt.raw_to_mcelsius == raw_to_mcelsius_v1_5);
    mt.thermal_base = mmio;
    assert(mt.raw_to_mcelsius(&mt, 1, 3500) == 34600);
    assert(mtk_read_temp(&tz, &temp) == 0 && temp == 0);
    mmio[TEMP_MSR0 / 4] = 1; mmio[TEMP_MSR1 / 4] = 1;
    assert(mtk_read_temp(&tz, &temp) == 0 && temp == THERMAL_TEMP_INVALID);
    puts("PASS non-MT6572 conversion/default/read semantics unchanged");
}
int main(void)
{
    test_efuses(); test_defaults(); test_samples(); test_other_soc_unchanged();
    return 0;
}
'''.replace("CONVERTER_SELECTION", selection)

harness = "\n\n".join((preamble, constants, invalid, declarations, functions,
                           extra_conversions, tests))
if args.emit:
    args.emit.write_text(harness)
with tempfile.TemporaryDirectory(prefix="mt6572-thermal-") as temp:
    cfile, binary = Path(temp) / "test.c", Path(temp) / "test"
    cfile.write_text(harness)
    cc = shlex.split(os.environ.get("HOSTCC", "cc"))
    subprocess.run(cc + ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                        "-Wno-sign-compare", "-Wno-unused-parameter", str(cfile),
                        "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True, timeout=10)
print("PASS production source SHA256", hashlib.sha256(source.encode()).hexdigest())
