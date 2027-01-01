#!/usr/bin/env python3
"""Exercise Wi-Fi work dispatch and worker teardown across driver restarts."""
from pathlib import Path
import subprocess
import tempfile


source = (Path(__file__).resolve().parents[2] / 'wifi/lx/src/lx_base.c').read_text()
worker = source[source.index('struct lx_workqueue {'):
                source.index('struct workqueue_struct *\nlinux_create_workqueue_common')]
destroy = source[source.index('void\nlinux_destroy_workqueue('):
                 source.index('static bool\nwork_can_queue_locked(')]
dispatch = source[source.index('static bool\nwork_can_queue_locked('):
                  source.index('#include "lx_work_cancel.inc"')]

model = r'''
#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#define __containerof(p, t, f) ((t *)((char *)(p) - offsetof(t, f)))
#define nitems(x) (sizeof(x) / sizeof((x)[0]))
#define atomic_set(p, v) (*(p) = (v))
#define atomic_read(p) (*(p))
#define SLICE_NS 5000000
enum { WORK_IDLE, WORK_QUEUED, WORK_DELAYED };
struct workqueue_struct { int pad; };
struct work_struct {
    void (*func)(struct work_struct *);
    unsigned state;
    struct workqueue_struct *work_queue;
};
struct delayed_work { struct work_struct work; };
static struct { struct delayed_work *work; } later[16];

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER, drained = PTHREAD_COND_INITIALIZER;
static void *lx_os_thread_self(void) { return (void *)pthread_self(); }
static void lx_os_lock(void) { pthread_mutex_lock(&lock); }
static void lx_os_unlock(void) { pthread_mutex_unlock(&lock); }
static void lx_os_sleep(void *, unsigned long long);
static void lx_os_wakeup(void *);
static void lx_clock_read(void) { }
static unsigned released, freed;
static void __attribute__((unused)) lx_thread_release(void) { released++; }
static void __attribute__((unused)) lx_os_free(void *p, size_t size);
'''

cases = r'''
static struct lx_workqueue q;
static unsigned calls;
static bool held, entered;

static void lx_os_free(void *p, size_t size)
{
    assert(p == &q && size == sizeof(q) && !q.count && !q.running);
    freed++;
}

static void lx_os_sleep(void *key, unsigned long long ns)
{
    assert(ns == 0);
    pthread_cond_signal(&drained);
    pthread_cond_wait(key == &q ? &ready : &drained, &lock);
}

static void lx_os_wakeup(void *key)
{
    if (key == &q) {
        pthread_cond_broadcast(&ready);
    } else {
        pthread_cond_broadcast(&drained);
    }
}

static void run(struct work_struct *work)
{
    lx_os_lock();
    if (++calls % 2) {
        assert(work_can_queue_locked(&q.shown, work));
        assert(work_queue_locked(&q.shown, work));
    }
    lx_os_unlock();
}

static void *start(void *p)
{
    worker(p);
    return NULL;
}

static void hold(struct work_struct *work)
{
    lx_os_lock();
    entered = true;
    pthread_cond_broadcast(&drained);
    while (held) pthread_cond_wait(&ready, &lock);
    calls++;
    lx_os_unlock();
}

static void *finish(void *p)
{
    linux_destroy_workqueue(p);
    return NULL;
}

int main(void)
{
    pthread_t thread;
    struct work_struct item = { .func = run };
    assert(linux_queue_work_on(0, &q.shown, &item));
    assert(!linux_queue_work_on(0, &q.shown, &item));
    assert(!pthread_create(&thread, NULL, start, &q));
    for (unsigned i = 0; i <= 1000; i++) {
        lx_os_lock();
        while (q.running || q.count) {
            pthread_cond_wait(&drained, &lock);
        }
        assert(calls == 2 * (i + 1));
        lx_os_unlock();
        if (i < 1000) {
            assert(linux_queue_work_on(0, &q.shown, &item));
        }
    }
    linux_destroy_workqueue(&q.shown);
    assert(freed == 1);
    assert(!pthread_join(thread, NULL) && released == 1);
    for (unsigned i = 0; i < 32; i++) {
        pthread_t closer;
        q = (struct lx_workqueue){0};
        struct work_struct first = { .func = hold }, second = { .func = hold };
        struct delayed_work timer = { .work = { .state = WORK_DELAYED, .work_queue = &q.shown } };
        later[3].work = &timer;
        held = true;
        entered = false;
        calls = 0;
        assert(linux_queue_work_on(0, &q.shown, &first));
        assert(linux_queue_work_on(0, &q.shown, &second));
        assert(!pthread_create(&thread, NULL, start, &q));
        lx_os_lock();
        while (!entered) pthread_cond_wait(&drained, &lock);
        assert(!pthread_create(&closer, NULL, finish, &q.shown));
        while (later[3].work) pthread_cond_wait(&drained, &lock);
        assert(timer.work.state == WORK_IDLE && timer.work.work_queue == NULL);
        assert(!work_can_queue_locked(&q.shown, &first));
        assert(freed == i + 1);
        held = false;
        pthread_cond_broadcast(&ready);
        lx_os_unlock();
        assert(!pthread_join(closer, NULL) && !pthread_join(thread, NULL));
        assert(calls == 2 && freed == i + 2 && released == i + 2);
    }
    puts("Wi-Fi worker: 1000 wakeups, idle shutdown and 32 busy restarts passed");
}
'''

with tempfile.TemporaryDirectory() as td:
    binary = Path(td) / 'worker'
    subprocess.run(['cc', '-Wall', '-Werror', '-pthread', '-fsanitize=address,undefined',
                    '-x', 'c', '-', '-o', binary],
                   input=model + worker + destroy + dispatch + cases, text=True, check=True)
    subprocess.run([binary], check=True, timeout=12)
