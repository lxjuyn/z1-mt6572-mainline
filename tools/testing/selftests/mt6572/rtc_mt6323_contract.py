#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host regression for the MT6323 firmware year/SOC register contracts.

Extract the production driver callbacks, match data, range setup and RTC-core
calendar/offset/alarm-import functions on every run. Register fixtures use the
MT6572 BSP's independent year-zero=1968 and AL_HOU[14:8] contracts, so a Linux
write/read round trip alone cannot hide an incompatible hardware encoding.

Run directly with Python 3 and a host C compiler. --output-dir retains generated
C, binary, log and source hashes; --mutation-checks verifies that restoring each
of the old year/range/FG errors makes the assertions fail. No hardware access,
cross compiler, kernel build or third-party Python modules are required.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[4]
DRIVER = "drivers/rtc/rtc-mt6397.c"
SOURCES = {}


def source(path):
    data = (ROOT / path).read_bytes()
    SOURCES[path] = hashlib.sha256(data).hexdigest()
    return data.decode()


def function(path, name):
    text = source(path)
    match = re.search(
        r"^(?:static )?(?:inline )?[\w *]+\b" + re.escape(name)
        + r"\([^;]+?\)\n\{", text, re.M
    )
    if not match:
        raise ValueError(f"Missing production function: {path}:{name}")
    end = text.index("{", match.start()) + 1
    depth = 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[match.start():end] + "\n"


def declaration(path, pattern):
    match = re.search(pattern, source(path), re.S | re.M)
    if not match:
        raise ValueError(f"Missing production declaration in {path}: {pattern}")
    return match.group() + "\n"


PREFIX = r'''
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef int64_t time64_t;
typedef uint64_t timeu64_t;
typedef uint64_t u64;
typedef uint32_t u32;
typedef uint16_t u16;
typedef uint8_t u8;
#define upper_32_bits(v) ((u32)((v) >> 32))
#define lower_32_bits(v) ((u32)(v))
#define BIT(n) (1U << (n))
#define GENMASK(h, l) (((~0U) >> (31 - (h))) & ((~0U) << (l)))
#define FIELD_GET(m, v) (((v) & (m)) >> __builtin_ctz(m))
#define FIELD_PREP(m, v) (((v) << __builtin_ctz(m)) & (m))
#define dev_dbg(...) ((void)0)
#define dev_warn(...) ((void)0)
#define dev_err(...) ((void)0)
#define trace_rtc_read_time(...) ((void)0)
#define trace_rtc_read_alarm(...) ((void)0)
#define RTC_FEATURE_ALARM 0
#define test_bit(n, bits) (!!(*(bits) & BIT(n)))
struct mutex { int depth; };
static void mutex_lock(struct mutex *m) { assert(m->depth == 0); m->depth++; }
static int mutex_lock_interruptible(struct mutex *m) { mutex_lock(m); return 0; }
static void mutex_unlock(struct mutex *m) { assert(m->depth == 1); m->depth--; }
struct rtc_time {
 int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year;
 int tm_wday, tm_yday, tm_isdst;
};
struct rtc_wkalrm { unsigned enabled, pending; struct rtc_time time; };
struct device { void *driver_data; struct device *parent; };
struct rtc_class_ops {
 int (*read_time)(struct device *, struct rtc_time *);
 int (*set_time)(struct device *, struct rtc_time *);
 int (*read_alarm)(struct device *, struct rtc_wkalrm *);
 int (*set_alarm)(struct device *, struct rtc_wkalrm *);
};
struct rtc_device {
 struct device dev;
 time64_t range_min, range_max, start_secs, offset_secs;
 bool set_start_time;
 struct mutex ops_lock;
 const struct rtc_class_ops *ops;
 unsigned long features[1];
};
struct regmap {
 u16 values[256];
 unsigned writes, triggers, trigger_reg, corrupt_reg;
 bool read_failure, write_failure, trigger_failure, corrupt_readback;
};
struct of_device_id { const char *compatible; const void *data; };
static int div_s64_rem(int64_t a, int32_t b, int *r) { *r = a % b; return a / b; }
static bool start_year_property;
static u32 start_year_value;
static int device_property_read_u32(void *d, const char *p, u32 *v)
{
 assert(!strcmp(p, "start-year"));
 if (!start_year_property) return -ENOENT;
 *v = start_year_value;
 return 0;
}
static void *dev_get_drvdata(struct device *d) { return d->driver_data; }
static unsigned index_of(struct regmap *m, unsigned r)
{ assert(!(r & 1)); assert(r / 2 < sizeof(m->values) / sizeof(*m->values)); return r / 2; }
static int regmap_read(struct regmap *m, unsigned r, unsigned *v)
{
 if (m->read_failure) return -EIO;
 *v = m->values[index_of(m, r)];
 return 0;
}
static int regmap_write(struct regmap *m, unsigned r, unsigned v)
{
 if (m->write_failure) return -EIO;
 if (r == m->trigger_reg) {
  if (m->trigger_failure) return -ETIMEDOUT;
  m->triggers++;
  if (m->corrupt_readback) m->values[index_of(m, m->corrupt_reg)] ^= 0x8000;
 }
 m->values[index_of(m, r)] = v;
 m->writes++;
 return 0;
}
static int regmap_bulk_read(struct regmap *m, unsigned r, u16 *v, unsigned n)
{
 if (m->read_failure) return -EIO;
 assert(index_of(m, r) + n <= sizeof(m->values) / sizeof(*m->values));
 memcpy(v, m->values + r / 2, n * sizeof(*v));
 return 0;
}
static int regmap_bulk_write(struct regmap *m, unsigned r, const u16 *v, unsigned n)
{
 if (m->write_failure) return -EIO;
 assert(index_of(m, r) + n <= sizeof(m->values) / sizeof(*m->values));
 memcpy(m->values + r / 2, v, n * sizeof(*v));
 m->writes++;
 return 0;
}
static int regmap_update_bits(struct regmap *m, unsigned r, unsigned mask, unsigned v)
{
 unsigned old;
 int ret = regmap_read(m, r, &old);
 return ret ? ret : regmap_write(m, r, (old & ~mask) | (v & mask));
}
/* This fixture models a successful CBUSY poll, not physical RTC settling. */
#define regmap_read_poll_timeout(m, r, value, condition, delay, timeout) \
 regmap_read((m), (r), &(value))
'''


TESTS = r'''
struct fixture {
 struct regmap map;
 struct device dev;
 struct rtc_device core;
 struct mt6397_rtc hw;
};
static void init(struct fixture *f, const char *compatible)
{
 memset(f, 0, sizeof(*f));
 for (unsigned i = 0; mt6397_rtc_of_match[i].compatible; i++)
  if (!strcmp(compatible, mt6397_rtc_of_match[i].compatible))
   f->hw.data = mt6397_rtc_of_match[i].data;
 assert(f->hw.data);
 f->hw.regmap = &f->map;
 f->hw.addr_base = 0x40; /* Exercise register addressing, not just offset zero. */
 f->hw.rtc_dev = &f->core;
 f->dev.driver_data = &f->hw;
 f->core.dev.parent = &f->dev;
 f->core.ops = &mtk_rtc_ops;
 f->core.features[0] = BIT(RTC_FEATURE_ALARM);
 f->map.trigger_reg = f->hw.addr_base + f->hw.data->wrtgr;
 f->map.corrupt_reg = f->hw.addr_base + MT6323_RTC_AL_HOU;
 mtk_rtc_set_range(&f->hw);
 rtc_device_get_offset(&f->core);
}
static u16 *reg(struct fixture *f, unsigned offset)
{ return &f->map.values[(f->hw.addr_base + offset) / 2]; }
static struct rtc_time calendar(int year, int month, int day, int hour, int min, int sec)
{
 struct rtc_time t;
 rtc_time64_to_tm(mktime64(year, month, day, hour, min, sec), &t);
 return t;
}
static void same_date(const struct rtc_time *a, const struct rtc_time *b)
{
 assert(a->tm_year == b->tm_year && a->tm_mon == b->tm_mon);
 assert(a->tm_mday == b->tm_mday && a->tm_hour == b->tm_hour);
 assert(a->tm_min == b->tm_min && a->tm_sec == b->tm_sec);
}
/* Independent BSP encoding: MT6323 year zero is 1968, FG is only bits 14:8. */
static void firmware_time(struct fixture *f, unsigned base, const struct rtc_time *t)
{
 u16 *v = reg(f, base);
 v[0] = t->tm_sec; v[1] = t->tm_min; v[2] = t->tm_hour;
 v[3] = t->tm_mday; v[4] = t->tm_wday + 1;
 v[5] = t->tm_mon + 1; v[6] = t->tm_year + 1900 - 1968;
}
static void test_dates(void)
{
 const int cases[][6] = {
  {1968, 1, 1, 0, 0, 0}, {1968, 2, 29, 12, 34, 56},
  {1969, 12, 31, 23, 59, 59}, {1970, 1, 1, 0, 0, 0},
  {2000, 2, 29, 12, 34, 56}, {2026, 11, 30, 23, 59, 59},
  {2027, 12, 31, 23, 59, 59}, {2028, 2, 29, 0, 0, 0},
  {2036, 3, 1, 0, 0, 0}, {2095, 12, 31, 23, 59, 59}
 };
 for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
  const int *c = cases[i];
  struct fixture f;
  struct rtc_time want = calendar(c[0], c[1], c[2], c[3], c[4], c[5]), got = {0};
  struct rtc_wkalrm alarm = { .enabled = 1, .time = want }, imported = {0};
  init(&f, "mediatek,mt6323-rtc");
  assert(f.core.range_min == mktime64(1968, 1, 1, 0, 0, 0));
  assert(f.core.range_max == mktime64(2095, 12, 31, 23, 59, 59));
  assert(!f.core.set_start_time && !f.core.offset_secs);
  /* Core compares against an unsigned range_max; negative Unix time fails. */
  assert(rtc_valid_range(&f.core, &want) == (c[0] < 1970 ? -ERANGE : 0));
  firmware_time(&f, RTC_TC_SEC, &want);
  assert(mtk_rtc_read_time(&f.dev, &got) == 0);
  same_date(&got, &want);
  assert(got.tm_wday == want.tm_wday);
  rtc_add_offset(&f.core, &got);
  same_date(&got, &want);
  /* Driver supports native 1968; the Linux public API rejects pre-1970. */
  assert(rtc_read_time(&f.core, &got) == (c[0] < 1970 ? -EINVAL : 0));
  got = want;
  rtc_subtract_offset(&f.core, &got);
  assert(mtk_rtc_set_time(&f.dev, &got) == 0);
  assert(reg(&f, RTC_TC_SEC)[6] == c[0] - 1968);
  assert(reg(&f, RTC_TC_SEC)[5] == c[1]);
  assert(reg(&f, RTC_TC_SEC)[3] == c[2]);
  assert(f.map.triggers == 1);

  *reg(&f, MT6323_RTC_AL_HOU) = 0xb2e0; /* FG50, reserved bits, hour0. */
  reg(&f, RTC_AL_SEC)[6] = 0xff80; /* Non-year bits must survive set_alarm. */
  rtc_subtract_offset(&f.core, &alarm.time);
  assert(mtk_rtc_set_alarm(&f.dev, &alarm) == 0);
  assert((reg(&f, RTC_AL_SEC)[6] & 0x7f) == c[0] - 1968);
  assert((reg(&f, RTC_AL_SEC)[6] & 0xff80) == 0xff80);
  assert((*reg(&f, MT6323_RTC_AL_HOU) & 0xffe0) == 0xb2e0);
  assert(f.map.triggers == 2);
  /* Import a pre-existing BSP alarm, not merely Linux's own set_alarm. */
  firmware_time(&f, RTC_AL_SEC, &want);
  reg(&f, RTC_AL_SEC)[6] |= 0xff80;
  *reg(&f, MT6323_RTC_AL_HOU) |= 0xb2e0;
  *reg(&f, RTC_IRQ_EN) = RTC_IRQ_EN_ONESHOT_AL;
  *reg(&f, RTC_PDN2) = RTC_PDN2_PWRON_ALARM;
  assert(mtk_rtc_read_alarm(&f.dev, &imported) == 0);
  same_date(&imported.time, &want);
  assert(imported.enabled && imported.pending);
  assert(__rtc_read_alarm(&f.core, &imported) == (c[0] < 1970 ? -EINVAL : 0));
  if (c[0] >= 1970) same_date(&imported.time, &want);
  assert(!f.hw.lock.depth && !f.core.ops_lock.depth);
  printf("PASS MT6323 BSP time/alarm %04d-%02d-%02d raw_year=%d%s\n",
         c[0], c[1], c[2], c[0] - 1968, c[0] < 1970 ? " (core rejects pre-1970)" : "");
 }
}
static void test_range(void)
{
 struct fixture f;
 init(&f, "mediatek,mt6323-rtc");
 struct rtc_time before = calendar(1967, 12, 31, 23, 59, 59);
 struct rtc_time after = calendar(2096, 1, 1, 0, 0, 0);
 assert(rtc_valid_range(&f.core, &before) == -ERANGE);
 assert(rtc_valid_range(&f.core, &after) == -ERANGE);
 struct rtc_time invalid = { .tm_year = 126, .tm_mon = 1, .tm_mday = 29 };
 assert(rtc_valid_tm(&invalid) == -EINVAL);
 /* Explicit DT start-year remains a core option; absent in the Z1 DTS. */
 start_year_property = true;
 start_year_value = 1968;
 init(&f, "mediatek,mt6323-rtc");
 assert(f.core.set_start_time && f.core.start_secs == f.core.range_min);
 assert(!f.core.offset_secs);
 start_year_value = 1970;
 init(&f, "mediatek,mt6323-rtc");
 assert(f.core.set_start_time && !f.core.start_secs);
 assert(f.core.offset_secs == 4039372800LL);
 struct rtc_time overlapping = calendar(2026, 11, 30, 12, 34, 56);
 struct rtc_time saved = overlapping;
 rtc_add_offset(&f.core, &overlapping);
 same_date(&overlapping, &saved);
 rtc_subtract_offset(&f.core, &overlapping);
 same_date(&overlapping, &saved);
 start_year_property = false;
 puts("PASS native range endpoints and invalid 2026 leap day");
}
static void test_other_pmics(void)
{
 const char *compatibles[] = {"mediatek,mt6357-rtc", "mediatek,mt6358-rtc", "mediatek,mt6397-rtc"};
 for (unsigned i = 0; i < sizeof(compatibles) / sizeof(*compatibles); i++) {
  struct fixture f;
  struct rtc_time want = calendar(2026, 11, 30, 12, 34, 56), got = {0};
  struct rtc_wkalrm a = {.enabled = 1, .time = want}, got_alarm = {0};
  init(&f, compatibles[i]);
  assert(mtk_rtc_year_offset(&f.hw) == 0);
  assert(f.core.range_min == mktime64(1900, 1, 1, 0, 0, 0));
  assert(f.core.range_max == mktime64(2027, 12, 31, 23, 59, 59));
  assert(f.core.start_secs == mktime64(1968, 1, 2, 0, 0, 0));
  assert(f.core.set_start_time && f.core.offset_secs == 4039286400LL);
  assert(mtk_rtc_set_time(&f.dev, &want) == 0);
  assert(reg(&f, RTC_TC_SEC)[6] == 126);
  assert(mtk_rtc_read_time(&f.dev, &got) == 0);
  same_date(&got, &want);
  assert(mtk_rtc_set_alarm(&f.dev, &a) == 0);
  assert((reg(&f, RTC_AL_SEC)[6] & 0x7f) == 126);
  assert(mtk_rtc_read_alarm(&f.dev, &got_alarm) == 0);
  same_date(&got_alarm.time, &want);
  printf("PASS unchanged %s epoch/range/time/alarm\n", compatibles[i]);
 }
}
static void test_fg(void)
{
 struct fixture f;
 init(&f, "mediatek,mt6323-rtc");
 for (unsigned high = 0; high <= 1; high++)
  for (unsigned low = 0; low <= 255; low++)
   for (unsigned soc = 1; soc <= 100; soc++) {
    u8 readback = 0, value = soc;
    unsigned seed = (high << 15) | (50 << 8) | low;
    unsigned triggers = f.map.triggers;
    *reg(&f, MT6323_RTC_AL_HOU) = seed;
    assert(mt6323_rtc_fg_read(&f.hw, 0, &readback, 1) == 0 && readback == 50);
    assert(mt6323_rtc_fg_write(&f.hw, 0, &value, 1) == 0);
    assert(*reg(&f, MT6323_RTC_AL_HOU) == ((seed & 0x80ff) | (soc << 8)));
    assert(f.map.triggers == triggers + 1 && !f.hw.lock.depth);
    assert(mt6323_rtc_fg_read(&f.hw, 0, &readback, 1) == 0 && readback == value);
   }
 /* Alarm programming also preserves the FG field and every other hour bit. */
 *reg(&f, MT6323_RTC_AL_HOU) = 0xb2f7;
 struct rtc_wkalrm a = {.enabled = 1, .time = calendar(2026, 12, 1, 9, 0, 0)};
 assert(mtk_rtc_set_alarm(&f.dev, &a) == 0);
 assert(*reg(&f, MT6323_RTC_AL_HOU) == 0xb2e9);
 u8 value = 42, result = 0;
 for (unsigned invalid = 0; invalid <= 127; invalid++) {
  if (invalid > 0 && invalid <= 100) continue;
  *reg(&f, MT6323_RTC_AL_HOU) = 0x8017 | (invalid << 8);
  assert(mt6323_rtc_fg_read(&f.hw, 0, &result, 1) == -ENODATA);
 }
 for (unsigned invalid = 0; invalid <= 255; invalid++) {
  if (invalid > 0 && invalid <= 100) continue;
  value = invalid;
  unsigned writes = f.map.writes;
  assert(mt6323_rtc_fg_write(&f.hw, 0, &value, 1) == -EINVAL);
  assert(f.map.writes == writes);
 }
 value = 42;
 assert(mt6323_rtc_fg_read(&f.hw, 1, &result, 1) == -EINVAL);
 assert(mt6323_rtc_fg_write(&f.hw, 1, &value, 1) == -EINVAL);
 assert(mt6323_rtc_fg_read(&f.hw, 0, &result, 2) == -EINVAL);
 assert(mt6323_rtc_fg_write(&f.hw, 0, &value, 2) == -EINVAL);
 f.map.read_failure = true;
 assert(mt6323_rtc_fg_read(&f.hw, 0, &result, 1) == -EIO);
 assert(mt6323_rtc_fg_write(&f.hw, 0, &value, 1) == -EIO);
 assert(!f.hw.lock.depth);
 f.map.read_failure = false;
 f.map.write_failure = true;
 assert(mt6323_rtc_fg_write(&f.hw, 0, &value, 1) == -EIO);
 assert(!f.hw.lock.depth);
 f.map.write_failure = false;
 f.map.trigger_failure = true;
 assert(mt6323_rtc_fg_write(&f.hw, 0, &value, 1) == -ETIMEDOUT);
 assert(!f.hw.lock.depth);
 f.map.trigger_failure = false;
 f.map.corrupt_readback = true;
 assert(mt6323_rtc_fg_write(&f.hw, 0, &value, 1) == -EIO);
 assert(!f.hw.lock.depth);
 puts("PASS 51200 FG preservation cases, alarm sharing, invalid SOC and I/O failures");
}
int main(void)
{
 test_dates();
 test_range();
 test_other_pmics();
 test_fg();
 puts("PASS production MT6323 RTC contracts (host register fixture; not board validation)");
 return 0;
}
'''


def generate():
    header = "include/linux/mfd/mt6397/rtc.h"
    text = PREFIX
    text += "\n".join(line for line in source(header).splitlines()
                      if line.startswith("#define RTC_")) + "\n"
    text += "\n".join(line for line in source(DRIVER).splitlines()
                      if line.startswith("#define MT6323_RTC_")) + "\n"
    for name in ("mtk_rtc_data", "mt6397_rtc"):
        text += declaration(header, r"^struct " + name + r" \{.*?^\};")
    for name in ("mt6323_rtc_data", "mt6358_rtc_data", "mt6397_rtc_data"):
        text += declaration(DRIVER, r"^static const struct mtk_rtc_data " + name + r" = \{.*?^\};")
    text += declaration(DRIVER, r"^static const struct of_device_id mt6397_rtc_of_match\[\] = \{.*?^\};")
    text += declaration("drivers/rtc/lib.c", r"^static const unsigned char rtc_days_in_month\[\] = \{.*?^\};")
    for path, name in (
        ("include/linux/rtc.h", "is_leap_year"),
        ("kernel/time/time.c", "mktime64"),
        ("drivers/rtc/lib.c", "rtc_month_days"),
        ("drivers/rtc/lib.c", "rtc_time64_to_tm"),
        ("drivers/rtc/lib.c", "rtc_tm_to_time64"),
        ("drivers/rtc/lib.c", "rtc_valid_tm"),
        ("drivers/rtc/class.c", "rtc_device_get_offset"),
        ("drivers/rtc/interface.c", "rtc_add_offset"),
        ("drivers/rtc/interface.c", "rtc_subtract_offset"),
        ("drivers/rtc/interface.c", "rtc_valid_range"),
        (DRIVER, "mtk_rtc_year_offset"),
        (DRIVER, "mtk_rtc_set_range"),
        (DRIVER, "mtk_rtc_write_trigger"),
        (DRIVER, "__mtk_rtc_read_time"),
        (DRIVER, "mtk_rtc_read_time"),
        (DRIVER, "mtk_rtc_set_time"),
        (DRIVER, "mtk_rtc_read_alarm"),
        (DRIVER, "mtk_rtc_set_alarm"),
        (DRIVER, "mt6323_rtc_fg_read"),
        (DRIVER, "mt6323_rtc_fg_write"),
        ("drivers/rtc/interface.c", "__rtc_read_time"),
        ("drivers/rtc/interface.c", "rtc_read_time"),
        ("drivers/rtc/interface.c", "rtc_read_alarm_internal"),
        ("drivers/rtc/interface.c", "__rtc_read_alarm"),
    ):
        text += function(path, name)
    text += declaration(DRIVER, r"^static const struct rtc_class_ops mtk_rtc_ops = \{.*?^\};")
    # Keep the range helper tested above connected to the real registration path.
    probe = function(DRIVER, "mtk_rtc_probe")
    assert probe.count("mtk_rtc_set_range(rtc);") == 1
    assert probe.index("mtk_rtc_set_range(rtc);") < probe.index("devm_rtc_register_device")
    return text + TESTS


def compile_run(text, directory, stem="rtc_mt6323_contract"):
    c_file = directory / (stem + ".c")
    binary = directory / stem
    c_file.write_text(text)
    # Existing driver/core int-pointer and signed-range comparisons are also
    # compiled verbatim; silence those known warnings, not other diagnostics.
    subprocess.run(shlex.split(os.environ.get("HOSTCC", "cc")) + [
        "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-parameter", "-Wno-pointer-sign", "-Wno-sign-compare",
        "-fsanitize=undefined", "-fno-sanitize-recover=undefined",
        str(c_file), "-o", str(binary)], check=True)
    result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=20)
    (directory / (stem + ".log")).write_text(result.stdout + result.stderr)
    return result


def run(directory, mutations):
    text = generate()
    result = compile_run(text, directory)
    print(result.stdout, end="")
    if result.returncode:
        raise RuntimeError(f"RTC regression failed ({result.returncode}): {result.stderr}")
    (directory / "source-sha256.json").write_text(json.dumps(SOURCES, indent=2) + "\n")
    if mutations:
        substitutions = {
            "old_epoch": ("? 68 : 0", "? 0 : 0"),
            "old_fg_mask": ("GENMASK(14, 8)", "GENMASK(15, 8)"),
            "old_range_wrap": ("rtc_dev->set_start_time = !year_offset;",
                               "rtc_dev->set_start_time = true;"),
            "read_time_epoch": ("data[RTC_OFFSET_YEAR] + mtk_rtc_year_offset(rtc);",
                                "data[RTC_OFFSET_YEAR];"),
            "write_time_epoch": ("data[RTC_OFFSET_YEAR] = tm->tm_year - mtk_rtc_year_offset(rtc);",
                                 "data[RTC_OFFSET_YEAR] = tm->tm_year;"),
            "read_alarm_epoch": ("(data[RTC_OFFSET_YEAR] & RTC_AL_YEA_MASK) +\n\t\t      mtk_rtc_year_offset(rtc);",
                                 "data[RTC_OFFSET_YEAR] & RTC_AL_YEA_MASK;"),
            "write_alarm_epoch": ("((tm->tm_year - mtk_rtc_year_offset(rtc)) &\n\t\t\t\t RTC_AL_YEA_MASK)",
                                  "(tm->tm_year & RTC_AL_YEA_MASK)"),
            "wrong_match": ('.compatible = "mediatek,mt6323-rtc", .data = &mt6323_rtc_data',
                            '.compatible = "mediatek,mt6323-rtc", .data = &mt6397_rtc_data'),
        }
        for name, (old, new) in substitutions.items():
            assert text.count(old) == 1, f"Mutation anchor changed: {name}"
            failed = compile_run(text.replace(old, new), directory, name)
            assert failed.returncode != 0, f"Mutation survived: {name}"
            assert "Assertion" in failed.stderr, f"Mutation failed unexpectedly: {failed.stderr}"
            print(f"PASS negative control rejected {name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", type=Path)
    parser.add_argument("--mutation-checks", action="store_true")
    args = parser.parse_args()
    if args.output_dir:
        args.output_dir.mkdir(parents=True, exist_ok=True)
        run(args.output_dir, args.mutation_checks)
    else:
        with tempfile.TemporaryDirectory(prefix="mt6323_rtc_contract_") as directory:
            run(Path(directory), args.mutation_checks)


if __name__ == "__main__":
    main()
