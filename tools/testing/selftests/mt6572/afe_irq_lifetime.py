#!/usr/bin/env python3
"""Host regression for production AFE STOP, IRQ and sync_stop callbacks.

Hold an IRQ after it snapshots both stream owners, execute STOP, and assert
sync_stop cannot return until both period callbacks finish. This models the
PCM-core lifetime barrier without hardware or kernel builds.
"""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[4]
source = (root / 'sound/soc/mediatek/mt6572/mt6572-afe-pcm.c').read_text()


def function(marker):
    start = source.index(marker)
    opening = source.index('{', start)
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


callbacks = '\n'.join(function(marker) for marker in (
    'static int mt6572_afe_awb_trigger(',
    'static int mt6572_afe_pcm_trigger(',
    'static int mt6572_afe_pcm_sync_stop(',
    'static irqreturn_t mt6572_afe_irq(',
))
# Also exercise the production register/status constants.
constants = '\n'.join(line for line in source.splitlines()
                      if line.startswith('#define AFE_') and '\\' not in line
                      and '(' not in line.split()[1])
harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#define BIT(n) (1U << (n))
#define GENMASK(h,l) ((~0U << (l)) & (~0U >> (31-(h))))
#define EINVAL 22
#define SNDRV_PCM_TRIGGER_START 1
#define SNDRV_PCM_TRIGGER_RESUME 2
#define SNDRV_PCM_TRIGGER_PAUSE_RELEASE 3
#define SNDRV_PCM_TRIGGER_STOP 4
#define SNDRV_PCM_TRIGGER_SUSPEND 5
#define SNDRV_PCM_TRIGGER_PAUSE_PUSH 6
#define IRQ_HANDLED 1
typedef int irqreturn_t;
struct snd_pcm_substream { int capture; int calls; };
struct regmap { unsigned int status; };
struct mt6572_afe {
 struct regmap *regmap;
 struct snd_pcm_substream *dl1_substream, *awb_substream;
 bool awb_mic;
 int irq;
};
struct snd_soc_component { struct mt6572_afe *data; };
#define snd_soc_component_get_drvdata(c) ((c)->data)
#define mt6572_afe_is_awb(s) ((s)->capture)
#define READ_ONCE(x) __atomic_load_n(&(x), __ATOMIC_ACQUIRE)
#define WRITE_ONCE(x,v) __atomic_store_n(&(x),(v),__ATOMIC_RELEASE)
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static bool irq_entered, release_irq, irq_done, sync_entered, sync_done;
static void regmap_read(struct regmap *map, unsigned int reg, unsigned int *out)
{ (void)reg; *out = map->status; }
static void regmap_write(struct regmap *m, unsigned int r, unsigned int v)
{ (void)m; (void)r; (void)v; }
static void regmap_set_bits(struct regmap *m, unsigned int r, unsigned int v)
{ (void)m; (void)r; (void)v; }
static void regmap_clear_bits(struct regmap *m, unsigned int r, unsigned int v)
{ (void)m; (void)r; (void)v; }
static void snd_pcm_period_elapsed(struct snd_pcm_substream *s)
{
 assert(s);
 pthread_mutex_lock(&gate);
 irq_entered = true;
 pthread_cond_broadcast(&changed);
 while (!release_irq) pthread_cond_wait(&changed, &gate);
 s->calls++;
 pthread_mutex_unlock(&gate);
}
static void synchronize_irq(int irq)
{
 assert(irq == 73);
 pthread_mutex_lock(&gate);
 sync_entered = true;
 pthread_cond_broadcast(&changed);
 while (!irq_done) pthread_cond_wait(&changed, &gate);
 pthread_mutex_unlock(&gate);
}
CALLBACKS
static void *run_irq(void *data)
{
 mt6572_afe_irq(73, data);
 pthread_mutex_lock(&gate);
 irq_done = true;
 pthread_cond_broadcast(&changed);
 pthread_mutex_unlock(&gate);
 return NULL;
}
static void *run_sync(void *data)
{
 assert(mt6572_afe_pcm_sync_stop(data, NULL) == 0);
 pthread_mutex_lock(&gate);
 sync_done = true;
 pthread_cond_broadcast(&changed);
 pthread_mutex_unlock(&gate);
 return NULL;
}
int main(void)
{
 struct regmap map = { .status = AFE_IRQ_MCU_STATUS_IRQ1 | AFE_IRQ_MCU_STATUS_IRQ2 };
 struct mt6572_afe afe = { .regmap = &map, .irq = 73 };
 struct snd_soc_component comp = { &afe };
 struct snd_pcm_substream dl1 = {}, awb = { .capture = 1 };
 pthread_t irq_thread, sync_thread;
 assert(mt6572_afe_pcm_trigger(&comp, &dl1, SNDRV_PCM_TRIGGER_START) == 0);
 assert(mt6572_afe_pcm_trigger(&comp, &awb, SNDRV_PCM_TRIGGER_START) == 0);
 assert(pthread_create(&irq_thread, NULL, run_irq, &afe) == 0);
 pthread_mutex_lock(&gate);
 while (!irq_entered) pthread_cond_wait(&changed, &gate);
 pthread_mutex_unlock(&gate);
 assert(mt6572_afe_pcm_trigger(&comp, &dl1, SNDRV_PCM_TRIGGER_STOP) == 0);
 assert(mt6572_afe_pcm_trigger(&comp, &awb, SNDRV_PCM_TRIGGER_STOP) == 0);
 assert(!READ_ONCE(afe.dl1_substream) && !READ_ONCE(afe.awb_substream));
 assert(pthread_create(&sync_thread, NULL, run_sync, &comp) == 0);
 pthread_mutex_lock(&gate);
 while (!sync_entered) pthread_cond_wait(&changed, &gate);
 assert(!sync_done && !irq_done);
 release_irq = true;
 pthread_cond_broadcast(&changed);
 pthread_mutex_unlock(&gate);
 pthread_join(irq_thread, NULL);
 pthread_join(sync_thread, NULL);
 assert(sync_done && dl1.calls == 1 && awb.calls == 1);
 mt6572_afe_irq(73, &afe);
 assert(dl1.calls == 1 && awb.calls == 1);
 return 0;
}
'''.replace('CALLBACKS', callbacks)
with tempfile.TemporaryDirectory(prefix='z1_afe_lifetime_') as temp:
    c = Path(temp) / 'test.c'
    binary = Path(temp) / 'test'
    c.write_text(constants + '\n' + harness)
    subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                    '-Wno-unused-parameter', '-pthread', str(c), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True, timeout=10)
print('PASS production AFE DL1/AWB STOP/IRQ lifetime barrier')
