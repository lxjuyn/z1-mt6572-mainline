#!/usr/bin/env python3
"""Compile actual MSDC functions against a host MMIO/locking fault injector.

No kernel, device, card, image or root permission is used. MSDC_SOURCE may point
at an older mtk-sd.c to demonstrate the failures (the source is never rewritten).
The harness models W1C interrupts, independently stuck DMA STOP/STS, reset/FIFO/
CKSTB failures and synchronous HSQ submission. It does not model real bus timing.
"""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

SOURCE = Path(os.environ.get('MSDC_SOURCE', Path(__file__).resolve().parents[4] / 'drivers/mmc/host/mtk-sd.c'))


def function(source, name):
    match = re.search(r'^static [^;{]*?\b' + name + r'\([^;{]*?\)\s*\{', source, re.M)
    if not match:
        raise ValueError('production function missing: ' + name)
    opening = source.index('{', match.start())
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[match.start():end]


PREAMBLE = r'''
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
typedef uint32_t u32;
typedef uint64_t u64;
#define BIT(n) (1U << (n))
#define GENMASK(h,l) ((~0U >> (31-(h))) & (~0U << (l)))
#define HZ 1000
static void log_sink(const char *fmt, ...) {}
#define dev_dbg(dev, ...) do { if (0) log_sink(__VA_ARGS__); } while (0)
#define dev_info(dev, ...) do { if (0) log_sink(__VA_ARGS__); } while (0)
#define dev_err(dev, ...) do { if (0) log_sink(__VA_ARGS__); } while (0)
#define dev_warn(dev, ...) do { if (0) log_sink(__VA_ARGS__); } while (0)
#define dev_err_ratelimited(dev, ...) do { if (0) log_sink(__VA_ARGS__); } while (0)
#define dev_warn_ratelimited(dev, ...) do { if (0) log_sink(__VA_ARGS__); } while (0)
#define WARN_ON(x) (!!(x))
#define MMC_CAP_NONREMOVABLE BIT(0)
#define MMC_CAP_SDIO_IRQ BIT(1)
#define MMC_CAP2_NO_SDIO BIT(0)
#define MMC_CAP2_NO_SD BIT(1)
#define MMC_CAP2_CQE BIT(2)
#define MMC_DATA_READ BIT(0)
#define MMC_DATA_WRITE BIT(1)
#define MMC_RSP_PRESENT BIT(0)
#define MMC_RSP_136 BIT(1)
#define MMC_RSP_R1B 5
#define MMC_RSP_R1B_NO_CRC 13
#define MMC_SEND_OP_COND 1
#define MMC_TIMING_LEGACY 0
#define MMC_TIMING_UHS_DDR50 1
#define MMC_TIMING_MMC_DDR52 2
#define MMC_TIMING_MMC_HS400 3
#define IRQ_HANDLED 1
typedef int irqreturn_t;
#define mmc_resp_type(cmd) ((cmd)->flags)
#define mmc_op_tuning(op) ((op) == 19 || (op) == 21)
#define mmc_op_multi(op) ((op) == 18 || (op) == 25)
#define time_before(a,b) ((long)((a)-(b)) < 0)
#define container_of(p,t,m) ((t *)((char *)(p)-offsetof(t,m)))
#define msecs_to_jiffies(n) (n)
static unsigned long jiffies = 100;
static void *system_percpu_wq;
struct work_struct { int unused; };
struct delayed_work { struct work_struct work; unsigned long delay; bool pending; };
typedef struct { pthread_mutex_t mutex; atomic_int held, attempts; pthread_t owner; } spinlock_t;
static void init_lock(spinlock_t *l) { pthread_mutex_init(&l->mutex, NULL); }
static bool owned(spinlock_t *l) { return atomic_load(&l->held) && pthread_equal(l->owner, pthread_self()); }
static void spin_lock(spinlock_t *l) {
    assert(!owned(l)); atomic_fetch_add(&l->attempts, 1);
    pthread_mutex_lock(&l->mutex); l->owner = pthread_self(); atomic_store(&l->held, 1);
}
static void after_unlock(spinlock_t *l);
static void spin_unlock(spinlock_t *l) {
    assert(owned(l)); atomic_store(&l->held, 0); pthread_mutex_unlock(&l->mutex); after_unlock(l);
}
#define spin_lock_irqsave(l,f) do { (f)=0; spin_lock(l); } while(0)
#define spin_unlock_irqrestore(l,f) do { (void)(f); spin_unlock(l); } while(0)
static void mod_delayed_work(void *q, struct delayed_work *w, unsigned long delay) { w->delay=delay; w->pending=true; }
static void cancel_delayed_work(struct delayed_work *w) { w->pending=false; }
struct mmc_data;
struct mmc_command { unsigned int opcode, arg, flags; int error; u32 resp[4]; struct mmc_data *data; };
struct mmc_data {
    unsigned int flags, blocks, blksz, bytes_xfered, host_cookie;
    int error, sg_count, sg_len; void *sg; struct mmc_command *stop;
};
struct mmc_request { struct mmc_command *cmd, *sbc, *stop; struct mmc_data *data; int completed; };
struct mmc_host { void *private, *card; u32 caps, caps2, actual_clock; };
struct msdc_compatible {
    bool recheck_sdio_irq, hs400_tune, support_new_tx; int clk_div_bits; u32 pad_tune_reg;
};
static struct msdc_compatible mt6572_compat = { .clk_div_bits=8 };
struct tuning { u32 iocon, emmc_top_control, emmc_top_cmd, pad_tune, pad_cmd_tune; };
struct device { int unused; };
struct platform_device { void *data; struct device dev; };
struct msdc_dma { void *gpd, *bd; unsigned long gpd_addr, bd_addr; };
struct mt_gpdma_desc { int unused; };
struct mt_bdma_desc { int unused; };
struct msdc_host {
    void *base, *top_base, *dev, *src_clk_cg;
    struct mmc_host *mmc; struct msdc_compatible *dev_comp;
    spinlock_t lock, request_lock; struct delayed_work req_timeout;
    struct mmc_request *mrq, *done_mrq; struct mmc_command *cmd; struct mmc_data *data;
    unsigned long req_deadline; int error, reset_error, clock_error;
    bool hsq_en, hs400_tuning, z1_direct_cid, internal_cd, z1_frozen; int irq;
    unsigned int mclk, timing, src_clk_freq, hs400_cmd_int_delay;
    u64 timeout_ns, timeout_clks, z1_cmd1_start_ns;
    struct tuning def_tune_para, saved_tune_para; struct msdc_dma dma;
};
#define mmc_priv(m) ((struct msdc_host *)(m)->private)
#define mmc_from_priv(h) ((h)->mmc)
static u32 regs[1024];
static struct msdc_host host;
static struct mmc_host mmc;
static bool stuck_reset, stuck_fifo, stuck_clock, stuck_stop, stuck_dma, reset_releases_dma;
static bool inject_late_crc, expect_inten_lock, fail_map;
static int clock_rc, polls, resets, maps, unmaps, callbacks, sdio_calls, detect_calls, cqe_calls, command_writes;
static struct mmc_request *hsq_next;
static atomic_int irq_gate, release_irq, timeout_entered;
static atomic_int remove_entered, allow_core_drain;
static int core_removed, work_synced, irq_synced, clock_gated, coherent_frees, sys_clock_released;
static bool cqe_add_new_event;
static u32 cqe_events;
static _Thread_local bool irq_thread_context;
static void after_unlock(spinlock_t *l) {
    if (irq_thread_context && l == &host.lock && atomic_load(&irq_gate) == 1) {
        atomic_store(&irq_gate, 2);
        while (!atomic_load(&release_irq)) sched_yield();
    }
}
static u32 readl(void *p) { return *(u32 *)p; }
static void writel(u32 v, void *p) {
    if (p == host.base + MSDC_INT) *(u32 *)p &= ~v;
    else *(u32 *)p = v;
    if (p == host.base + SDC_CMD) command_writes++;
}
static void sdr_set_bits(void *p, u32 b) {
    if (expect_inten_lock && p == host.base + MSDC_INTEN) assert(owned(&host.lock));
    writel(readl(p) | b, p);
}
static void sdr_clr_bits(void *p, u32 b) {
    if (expect_inten_lock && p == host.base + MSDC_INTEN) assert(owned(&host.lock));
    writel(readl(p) & ~b, p);
}
static void sdr_set_field(void *p, u32 b, u32 v) {
    writel((readl(p) & ~b) | ((v << __builtin_ctz(b)) & b), p);
}
static void poll_step(void *p) {
    if (p == host.base + MSDC_CFG) {
        if (readl(p) & MSDC_CFG_RST) {
            resets++;
            if (!stuck_reset) { *(u32 *)p &= ~MSDC_CFG_RST;
                if (reset_releases_dma) regs[MSDC_DMA_CFG/4] &= ~MSDC_DMA_CFG_STS; }
        }
        if (!stuck_clock) *(u32 *)p |= MSDC_CFG_CKSTB;
    }
    if (p == host.base + MSDC_FIFOCS && !stuck_fifo) *(u32 *)p &= ~MSDC_FIFOCS_CLR;
    if (p == host.base + MSDC_DMA_CTRL && !stuck_stop) *(u32 *)p &= ~MSDC_DMA_CTRL_STOP;
    if (p == host.base + MSDC_DMA_CFG && !stuck_dma) *(u32 *)p &= ~MSDC_DMA_CFG_STS;
    if (p == host.base + MSDC_DMA_CFG && inject_late_crc) {
        regs[MSDC_INT/4] |= MSDC_INT_DATCRCERR; inject_late_crc=false;
    }
}
/* A zero timeout is a real infinite wait; the Python watchdog catches old code. */
#define readl_poll_timeout_atomic(addr,val,cond,delay,timeout) ({ \
    void *p_=(addr); int rc_=-ETIMEDOUT; unsigned int n_=0; polls++; \
    assert(!(timeout) || ((delay) > 0 && (timeout) <= 20000)); \
    do { poll_step(p_); (val)=readl(p_); if (cond) { rc_=0; break; } \
         if (!(timeout)) usleep(1000); \
    } while (!(timeout) || ++n_ < 8); rc_; })
#define readl_poll_timeout readl_poll_timeout_atomic
static int clk_prepare_enable(void *p) { return clock_rc; }
static void clk_disable_unprepare(void *p) {}
static void msdc_set_timeout(struct msdc_host *h, u64 ns, u64 clks) {}
static void msdc_new_tx_setting(struct msdc_host *h) {}
static void msdc_recheck_sdio_irq(struct msdc_host *h) {}
static void msdc_track_cmd_data(struct msdc_host *h, struct mmc_command *c) {}
static int dma_map_sg(void *dev, void *sg, int n, int dir) { maps++; return fail_map ? 0 : 1; }
static void dma_unmap_sg(void *dev, void *sg, int n, int dir) {
    assert(!(regs[MSDC_DMA_CFG/4] & MSDC_DMA_CFG_STS)); unmaps++;
}
#define mmc_get_dma_dir(d) ((d)->flags)
static void msdc_dma_setup(struct msdc_host *h, struct msdc_dma *dma, struct mmc_data *d) {
    assert(!(regs[MSDC_DMA_CFG/4] & MSDC_DMA_CFG_STS)); regs[MSDC_DMA_CFG/4] |= MSDC_DMA_CFG_STS;
}
static u32 msdc_cmd_prepare_raw_cmd(struct msdc_host *h, struct mmc_request *m, struct mmc_command *c) { return c->opcode; }
static bool mmc_card_mmc(void *card) { return card != NULL; }
static u64 ktime_get_ns(void) { return 100000; }
static void sdio_signal_irq(struct mmc_host *m) { assert(!owned(&host.request_lock)); sdio_calls++; }
static void mmc_detect_change(struct mmc_host *m, int d) { assert(!owned(&host.request_lock)); detect_calls++; }
static void __msdc_enable_sdio_irq(struct msdc_host *h, int en) { sdr_clr_bits(h->base + MSDC_INTEN, MSDC_INT_SDIOIRQ); }
static irqreturn_t msdc_cmdq_irq(struct msdc_host *h, u32 e) {
    cqe_calls++; cqe_events=e;
    if (cqe_add_new_event) regs[MSDC_INT/4] |= MSDC_INT_DATCRCERR;
    return IRQ_HANDLED;
}
static void *platform_get_drvdata(struct platform_device *p) { return p->data; }
static void platform_set_drvdata(struct platform_device *p, void *data) { p->data=data; }
static int pm_runtime_get_sync(void *d) { return 0; }
static void pm_runtime_disable(void *d) {}
static void pm_runtime_put_noidle(void *d) {}
static void device_init_wakeup(void *d, bool on) {}
static void mmc_remove_host(struct mmc_host *m) {
    atomic_store(&remove_entered,1);
    while (!atomic_load(&allow_core_drain)) sched_yield();
    assert(!host.mrq); core_removed=1;
}
static void cancel_delayed_work_sync(struct delayed_work *w) {
    assert(core_removed); work_synced=1; w->pending=false;
}
static void synchronize_irq(int irq) { assert(!regs[MSDC_INTEN/4]); irq_synced=1; }
static void msdc_gate_clock(struct msdc_host *h) { assert(core_removed && work_synced && irq_synced); clock_gated=1; }
static void msdc_z1_disable_sys_clk(struct msdc_host *h) { assert(clock_gated); sys_clock_released++; }
static void dma_free_coherent(void *dev, size_t size, void *p, unsigned long addr) {
    assert(core_removed && work_synced && irq_synced && clock_gated);
    assert(!host.mrq && !(regs[MSDC_DMA_CFG/4] & MSDC_DMA_CFG_STS)); coherent_frees++;
}
static void msdc_z1_freeze(struct msdc_host *h, bool off) { assert(!"registered Z1 host skipped mmc_remove_host"); }
static void msdc_ops_request(struct mmc_host *, struct mmc_request *);
static void msdc_post_req(struct mmc_host *, struct mmc_request *, int);
static void mmc_request_done(struct mmc_host *m, struct mmc_request *r) {
    assert(!owned(&host.request_lock)); assert(!owned(&host.lock));
    assert(r->completed++ == 0); callbacks++;
}
static bool mmc_hsq_finalize_request(struct mmc_host *m, struct mmc_request *r) {
    assert(!owned(&host.request_lock)); assert(!owned(&host.lock));
    if (!host.hsq_en) return false;
    /* The MMC CQE post_req may be scheduled later; doing it immediately is legal. */
    msdc_post_req(m, r, 0); mmc_request_done(m, r);
    if (hsq_next) { struct mmc_request *next=hsq_next; hsq_next=NULL; msdc_ops_request(m, next); }
    return true;
}
'''

MAIN = r'''
static void setup(bool emmc) {
    host = (struct msdc_host){ .base=regs, .mmc=&mmc, .dev_comp=&mt6572_compat, .src_clk_freq=200000000 };
    mmc = (struct mmc_host){ .private=&host, .card=(void *)1,
        .caps=emmc ? MMC_CAP_NONREMOVABLE : 0, .caps2=MMC_CAP2_NO_SDIO };
    init_lock(&host.lock); init_lock(&host.request_lock);
}
static void init_req(struct mmc_request *r, struct mmc_command *c, struct mmc_data *d) {
    *c=(struct mmc_command){ .opcode=d ? 17 : 13, .data=d };
    *r=(struct mmc_request){ .cmd=c, .data=d };
    if (d) *d=(struct mmc_data){ .flags=MMC_DATA_READ, .blocks=8, .blksz=512, .sg_len=1 };
}
static void irq_event(u32 event) { regs[MSDC_INT/4] |= event; msdc_irq(0, &host); }
static void start_data(struct mmc_request *r) {
    msdc_ops_request(&mmc, r); irq_event(MSDC_INT_CMDRDY); assert(host.data == r->data);
}
static void complete_data(void) { irq_event(MSDC_INT_XFER_COMPL); }
static void timeout_now(void) { msdc_request_timeout(&host.req_timeout.work); }
static void *timeout_thread(void *arg) { atomic_store(&timeout_entered,1); timeout_now(); return NULL; }
static void *remove_thread(void *arg) { msdc_drv_remove(arg); return NULL; }
static void *irq_thread(void *arg) { irq_thread_context=true; msdc_irq(0,&host); return NULL; }
static void wait_flag(atomic_int *flag, int value) {
    for (int n=0; n<1000000; n++) {
        if (atomic_load(flag) == value) return; sched_yield();
    }
    assert(!"thread did not reach test gate");
}
static void wait_attempt(int previous) {
    for (int n=0; n<1000000; n++) {
        if (atomic_load(&host.request_lock.attempts) > previous) return; sched_yield();
    }
    assert(!"timeout worker did not reach request_lock");
}
int main(int argc, char **argv) {
    assert(argc == 2); const char *test=argv[1];
    struct mmc_request r, next; struct mmc_command c, nc; struct mmc_data d, nd;
    setup(true); init_req(&r,&c,&d); init_req(&next,&nc,&nd);
    if (!strcmp(test,"reset")) {
        stuck_reset=true; msdc_reset_hw(&host); assert(host.reset_error == -ETIMEDOUT); assert(polls == 1);
    } else if (!strcmp(test,"fifo")) {
        stuck_fifo=true; msdc_reset_hw(&host); assert(host.reset_error == -ETIMEDOUT); assert(polls == 2);
    } else if (!strcmp(test,"reset-recovery")) {
        host.reset_error=-ETIMEDOUT; msdc_reset_hw(&host); assert(host.reset_error == 0); assert(polls == 2);
    } else if (!strcmp(test,"clock")) {
        stuck_clock=true; int rc=msdc_set_mclk(&host,MMC_TIMING_LEGACY,400000);
        assert(rc == -ETIMEDOUT && host.clock_error == rc); assert(!host.mclk && !mmc.actual_clock);
    } else if (!strcmp(test,"clock-enable")) {
        clock_rc=-EIO; assert(msdc_set_mclk(&host,MMC_TIMING_LEGACY,400000) == -EIO);
        assert(host.clock_error == -EIO && !host.mclk && !mmc.actual_clock);
    } else if (!strcmp(test,"clock-recovery")) {
        host.clock_error=-ETIMEDOUT; assert(!msdc_set_mclk(&host,MMC_TIMING_LEGACY,400000));
        assert(!host.clock_error && host.mclk == 400000 && mmc.actual_clock == 400000);
    } else if (!strcmp(test,"success") || !strcmp(test,"sd-success")) {
        if (test[0]=='s' && test[1]=='d') mmc.caps=0;
        expect_inten_lock=true; start_data(&r); complete_data();
        assert(callbacks == 1 && unmaps == 1 && !d.error && d.bytes_xfered == 4096);
        assert(!host.mrq && !host.data && !host.cmd);
    } else if (!strcmp(test,"late-crc")) {
        start_data(&r); inject_late_crc=true; complete_data();
        assert(callbacks == 1 && unmaps == 1 && d.error == -EILSEQ && !d.bytes_xfered);
    } else if (!strcmp(test,"stop-timeout")) {
        start_data(&r); stuck_stop=true; complete_data();
        assert(callbacks == 1 && unmaps == 1 && d.error == -ETIMEDOUT && !d.bytes_xfered);
    } else if (!strcmp(test,"dma-busy") || !strcmp(test,"sd-dma-busy")) {
        if (test[0]=='s') mmc.caps=0;
        start_data(&r); stuck_dma=true; complete_data();
        assert(host.mrq == &r && host.data == &d && !callbacks && !unmaps);
        assert(d.error == -ETIMEDOUT && !d.bytes_xfered && d.host_cookie);
        jiffies=host.req_deadline; timeout_now(); assert(!callbacks && !unmaps && host.mrq == &r);
        stuck_dma=false; jiffies=host.req_deadline; timeout_now();
        assert(callbacks == 1 && unmaps == 1 && d.error == -ETIMEDOUT && !d.bytes_xfered);
    } else if (!strcmp(test,"dma-reset-idle")) {
        start_data(&r); stuck_dma=true; reset_releases_dma=true; complete_data();
        assert(callbacks == 1 && unmaps == 1 && d.error == -ETIMEDOUT && !d.bytes_xfered && resets);
    } else if (!strcmp(test,"stale-timeout")) {
        msdc_ops_request(&mmc,&r); jiffies=host.req_deadline;
        spin_lock(&host.request_lock); int before=atomic_load(&host.request_lock.attempts);
        pthread_t t; assert(!pthread_create(&t,NULL,timeout_thread,NULL)); wait_attempt(before);
        /* IRQ wins the lock and moves from command to data before old work resumes. */
        msdc_cmd_done(&host,MSDC_INT_CMDRDY,&r,&c);
        spin_unlock(&host.request_lock); pthread_join(t,NULL);
        assert(host.mrq == &r && host.data == &d && !d.error && !callbacks);
        assert(host.req_timeout.delay == DAT_TIMEOUT); complete_data(); assert(callbacks == 1);
    } else if (!strcmp(test,"irq-timeout-once")) {
        start_data(&r); jiffies=host.req_deadline; spin_lock(&host.request_lock);
        int before=atomic_load(&host.request_lock.attempts); pthread_t t;
        assert(!pthread_create(&t,NULL,timeout_thread,NULL)); wait_attempt(before);
        msdc_data_xfer_done(&host,MSDC_INT_XFER_COMPL,&r,&d);
        struct mmc_request *done=msdc_take_done(&host); spin_unlock(&host.request_lock);
        msdc_finish_request(&host,done); pthread_join(t,NULL);
        assert(callbacks == 1 && unmaps == 1 && !d.error && !host.mrq);
    } else if (!strcmp(test,"hsq-reentry")) {
        host.hsq_en=true; msdc_pre_req(&mmc,&r); msdc_pre_req(&mmc,&next); hsq_next=&next;
        start_data(&r); complete_data();
        assert(callbacks == 1 && unmaps == 1 && host.mrq == &next && host.cmd == &nc);
        assert(!host.error && maps == 2); irq_event(MSDC_INT_CMDRDY); complete_data();
        assert(callbacks == 2 && unmaps == 2 && !host.mrq);
    } else if (!strcmp(test,"hsq-error-reentry")) {
        host.hsq_en=true; msdc_pre_req(&mmc,&r); msdc_pre_req(&mmc,&next); hsq_next=&next;
        start_data(&r); irq_event(MSDC_INT_DATTMO);
        assert(callbacks == 1 && unmaps == 1 && host.mrq == &next && host.cmd == &nc && !host.error);
        int oldresets=resets; irq_event(MSDC_INT_CMDRDY); complete_data();
        assert(callbacks == 2 && unmaps == 2 && resets == oldresets && !nd.error);
    } else if (!strcmp(test,"map-failure")) {
        fail_map=true; msdc_ops_request(&mmc,&r); assert(callbacks == 1 && !unmaps && !command_writes);
        assert(c.error == -ENOSPC && !host.mrq);
    } else if (!strcmp(test,"irq-timeout-hsq")) {
        host.hsq_en=true; msdc_pre_req(&mmc,&r); msdc_pre_req(&mmc,&next); hsq_next=&next;
        msdc_ops_request(&mmc,&r); jiffies=DAT_TIMEOUT+100;
        regs[MSDC_INT/4] |= MSDC_INT_CMDRDY; atomic_store(&irq_gate,1);
        pthread_t it, tt; assert(!pthread_create(&it,NULL,irq_thread,NULL)); wait_flag(&irq_gate,2);
        assert(!pthread_create(&tt,NULL,timeout_thread,NULL)); wait_flag(&timeout_entered,1);
        /* IRQ has snapshotted pointers and dropped the INTEN lock. Its request
         * lock must still exclude timeout until the command/data transition. */
        bool serialized=atomic_load(&host.request_lock.held);
        if (serialized) {
            while (atomic_load(&host.request_lock.attempts) < 3) sched_yield();
            atomic_store(&release_irq,1); pthread_join(it,NULL); pthread_join(tt,NULL);
            assert(!callbacks && host.mrq == &r && host.data == &d && !c.error && !d.error);
        } else {
            /* Old IRQ drops its only lock before using saved cmd/mrq. Timeout
             * completes r and HSQ launches next before IRQ consumes old cmd. */
            pthread_join(tt,NULL); atomic_store(&release_irq,1); pthread_join(it,NULL);
            assert(host.mrq == &next && host.cmd == &nc && callbacks == 1 && !nc.error);
            assert(!"IRQ used an unprotected command snapshot across HSQ handoff");
        }
    } else if (!strcmp(test,"busy-during-tuning") || !strcmp(test,"data-busy-during-tuning")) {
        host.hs400_tuning=true;
        regs[SDC_STS/4] = test[0]=='d' ? SDC_STS_SDCBUSY : SDC_STS_CMDBUSY;
        msdc_ops_request(&mmc,&r);
        assert(callbacks == 1 && unmaps == 1 && !host.mrq && c.error == -ETIMEDOUT);
        assert(!command_writes && !(regs[MSDC_DMA_CFG/4] & MSDC_DMA_CFG_STS));
    } else if (!strcmp(test,"remove-idle") || !strcmp(test,"z1-remove-busy")) {
        struct platform_device p={ .data=&mmc }; host.z1_direct_cid=(test[0]=='z');
        if (host.z1_direct_cid) {
            start_data(&r); stuck_dma=true; complete_data(); assert(host.req_timeout.pending);
            pthread_t t; assert(!pthread_create(&t,NULL,remove_thread,&p)); wait_flag(&remove_entered,1);
            assert(!coherent_frees && !work_synced && host.mrq == &r && host.req_timeout.pending);
            stuck_dma=false; jiffies=host.req_deadline; timeout_now();
            atomic_store(&allow_core_drain,1); pthread_join(t,NULL);
            assert(callbacks == 1 && unmaps == 1 && d.error == -ETIMEDOUT);
            assert(sys_clock_released == 1);
        } else { atomic_store(&allow_core_drain,1); host.req_timeout.pending=true; msdc_drv_remove(&p); }
        assert(core_removed && work_synced && irq_synced && clock_gated && coherent_frees == 2);
        assert(!p.data && !host.req_timeout.pending);
    } else if (!strcmp(test,"fault-during-tuning")) {
        host.hs400_tuning=true; host.clock_error=-ETIMEDOUT;
        msdc_ops_request(&mmc,&r);
        assert(callbacks == 1 && unmaps == 1 && !host.mrq && c.error == -ETIMEDOUT);
        assert(!command_writes && !(regs[MSDC_DMA_CFG/4] & MSDC_DMA_CFG_STS));
    } else if (!strcmp(test,"stale-cmd")) {
        msdc_ops_request(&mmc,&next); c.error=-EIO;
        spin_lock(&host.request_lock); msdc_cmd_done(&host,MSDC_INT_CMDTMO,&r,&c); spin_unlock(&host.request_lock);
        assert(host.mrq == &next && host.cmd == &nc && !callbacks && !nc.error);
    } else if (!strcmp(test,"cqe-side-events")) {
        mmc.caps2 |= MMC_CAP2_CQE; host.internal_cd=true;
        regs[MSDC_INTEN/4]=MSDC_INT_CMDQ | MSDC_INT_SDIOIRQ | MSDC_INT_CDSC;
        irq_event(regs[MSDC_INTEN/4]); assert(cqe_calls == 1 && sdio_calls == 1 && detect_calls == 1);
    } else if (!strcmp(test,"cqe-errors")) {
        mmc.caps2 |= MMC_CAP2_CQE; regs[MSDC_INTEN/4]=MSDC_INT_CMDQ;
        irq_event(MSDC_INT_CMDQ | MSDC_INT_RSPCRCERR | MSDC_INT_DATCRCERR);
        assert(cqe_calls == 1 && (cqe_events & MSDC_INT_RSPCRCERR) && (cqe_events & MSDC_INT_DATCRCERR));
        assert(!regs[MSDC_INT/4]);
        cqe_add_new_event=true; irq_event(MSDC_INT_CMDQ);
        assert(!(cqe_events & (MSDC_INT_RSPCRCERR | MSDC_INT_DATCRCERR)));
        assert(regs[MSDC_INT/4] == MSDC_INT_DATCRCERR);
        /* Same error bit arrives again in the callback: a late W1C of the
         * old snapshot would erase that new event. */
        irq_event(MSDC_INT_CMDQ);
        assert(cqe_events & MSDC_INT_DATCRCERR);
        assert(regs[MSDC_INT/4] == MSDC_INT_DATCRCERR);
    } else if (!strcmp(test,"stale-timeout-next")) {
        host.hsq_en=true; msdc_pre_req(&mmc,&r); msdc_pre_req(&mmc,&next); hsq_next=&next;
        start_data(&r); jiffies=host.req_deadline; complete_data(); timeout_now();
        assert(host.mrq == &next && host.cmd == &nc && !nc.error && callbacks == 1);
    } else return 2;
    printf("%s: passed\n",test); return 0;
}
'''


def harness(source):
    # Constants and bodies are copied verbatim. Only hardware/core services are mocked.
    constants = '\n'.join(re.findall(r'^#define (?:MSDC_|SDC_|PAD_CMD_|EMMC_TOP_|REQ_|DAT_TIMEOUT|MAX_BD_NUM)\w*[^\n]*(?:\\\n[^\n]*)*', source, re.M))
    names = ['msdc_prepare_data', 'msdc_data_prepared', 'msdc_unprepare_data',
             'msdc_reset_hw', 'msdc_recover_hw', 'msdc_set_mclk', 'msdc_pre_req', 'msdc_post_req',
             'msdc_is_mt6572_emmc', 'msdc_auto_cmd_done', 'msdc_start_data',
             'msdc_request_done', 'msdc_cmd_done', 'msdc_cmd_is_ready', 'msdc_start_command',
             'msdc_cmd_next', 'msdc_ops_request', 'msdc_data_xfer_next', 'msdc_data_xfer_done',
             'msdc_request_timeout', 'msdc_irq', 'msdc_deinit_hw', 'msdc_drv_remove']
    new_helpers = ['msdc_arm_timeout', 'msdc_take_done', 'msdc_finish_request']
    available = [n for n in new_helpers if re.search(r'\b' + n + r'\([^;]*?\)\s*\{', source)]
    # The compatibility shims let the same scenarios run on the old production
    # entry points. They do not add serialization, deadlines or completion safety.
    compat = ''
    if 'msdc_take_done' not in available:
        compat += 'static struct mmc_request *msdc_take_done(struct msdc_host *h) { return NULL; }\n'
    if 'msdc_finish_request' not in available:
        compat += 'static void msdc_finish_request(struct msdc_host *h, struct mmc_request *r) {}\n'
    all_names = available + names
    bodies = [function(source, n) for n in all_names]
    protos = '\n'.join(b[:b.index('{')].strip() + ';' for b in bodies)
    masks = '\n'.join(re.findall(r'^static const u32 (?:cmd|data)_ints_mask[^;]+;', source, re.M))
    # MMIO stubs refer to the extracted constants, so put constants first.
    prefix, rest = PREAMBLE.split('static u32 regs[1024];', 1)
    return prefix + constants + '\nstatic u32 regs[1024];' + rest + masks + '\n' + protos + '\n' + compat + '\n'.join(bodies) + MAIN


class MsdcLifetimeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory(prefix='z1-msdc-lifetime-')
        c = Path(cls.directory.name) / 'test.c'
        cls.binary = c.with_suffix('')
        c.write_text(harness(SOURCE.read_text()))
        result = subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                                 '-Wno-unused-function', '-Wno-unused-parameter',
                                 '-Wno-unused-value', '-Wno-misleading-indentation',
                                 '-pthread', '-O1', '-g', str(c), '-o', str(cls.binary)],
                                capture_output=True, text=True)
        if result.returncode:
            raise RuntimeError(result.stderr)

    @classmethod
    def tearDownClass(cls):
        cls.directory.cleanup()

    def scenario(self, name):
        result = subprocess.run([str(self.binary), name], capture_output=True, text=True, timeout=2)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('passed', result.stdout)


for _case in ('reset', 'fifo', 'reset-recovery', 'clock', 'clock-enable', 'clock-recovery',
              'success', 'sd-success', 'late-crc', 'stop-timeout', 'dma-busy', 'sd-dma-busy',
              'dma-reset-idle', 'stale-timeout', 'irq-timeout-once', 'hsq-reentry',
              'hsq-error-reentry', 'map-failure', 'stale-cmd', 'cqe-side-events', 'stale-timeout-next',
              'irq-timeout-hsq', 'fault-during-tuning', 'busy-during-tuning', 'data-busy-during-tuning',
              'remove-idle', 'z1-remove-busy', 'cqe-errors'):
    setattr(MsdcLifetimeTests, 'test_' + _case.replace('-', '_'), lambda self, case=_case: self.scenario(case))


if __name__ == '__main__':
    unittest.main(verbosity=2)
