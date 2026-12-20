#define _POSIX_C_SOURCE 200809L
#include "compile/pool/compiler.h"
#include "core/host/linux/host.h"
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef struct job job;
struct job {
	c64_frozen request;
	c64_digest identity;
	job *next, **prev, *hash;
	unsigned refs, priority;
	bool running, done;
	c64_status status;
	c64_artifact *artifact;
};
struct c64_ticket {
	c64_pool *pool;
	job *work;
};
typedef struct {
	c64_pool *pool;
	pthread_t thread;
	c64_worker process;
	bool demand;
} worker_slot;
struct c64_pool {
	pthread_mutex_t lock;
	pthread_cond_t ready, complete;
	clockid_t wait_clock;
	job *heads[4], **tails[4], *buckets[1024];
	unsigned threads, keys, tickets, active, skipped[4];
	bool stopping, joined, paused;
	char *path;
	c64_compile_fn compile;
	void *opaque;
	worker_slot workers[];
};

static unsigned bucket(c64_digest id) {
	return id.bytes[0] | ((unsigned)(id.bytes[1] & 3) << 8);
}
static void unlink_queue(c64_pool *p, job *j) {
	*j->prev = j->next;
	if (j->next)
		j->next->prev = j->prev;
	else
		p->tails[j->priority] = j->prev;
	j->prev = nullptr;
	j->next = nullptr;
}
static void enqueue(c64_pool *p, job *j, unsigned priority) {
	j->priority = priority;
	j->prev = p->tails[priority];
	*j->prev = j;
	p->tails[priority] = &j->next;
}
static void finish(c64_pool *p, job *j, c64_status status) {
	job **slot = &p->buckets[bucket(j->identity)];
	while (*slot != j)
		slot = &(*slot)->hash;
	*slot = j->hash;
	--p->keys;
	j->done = true;
	j->status = status;
	pthread_cond_broadcast(&p->complete);
	if (!j->refs) {
		free(j->artifact);
		free(j);
	}
}
static void *work(void *opaque) {
	worker_slot *w = opaque;
	c64_pool *p = w->pool;
	pthread_mutex_lock(&p->lock);
	while (!p->stopping) {
		if (p->paused) {
			pthread_cond_wait(&p->ready, &p->lock);
			continue;
		}
		unsigned selected = 4;
		for (unsigned i = 0; i < (w->demand ? 1u : 4u); ++i) {
			if (!p->heads[i])
				continue;
			if (selected == 4 || (p->skipped[i] >= 32 && p->skipped[i] > p->skipped[selected]))
				selected = i;
		}
		job *j = selected == 4 ? nullptr : p->heads[selected];
		if (!j) {
			pthread_cond_wait(&p->ready, &p->lock);
			continue;
		}
		if (!w->demand)
			for (unsigned i = 0; i < 4; ++i)
				p->skipped[i] = i == selected || !p->heads[i] ? 0 : p->skipped[i] + 1;
		unlink_queue(p, j);
		j->running = true;
		++p->active;
		pthread_mutex_unlock(&p->lock);
		c64_artifact *a = malloc(sizeof(*a));
		c64_status st = !a                ? C64_ERR_NOMEM
						: p->compile      ? p->compile(p->opaque, &j->request, a)
						: w->process.path ? c64_worker_compile_retry(&w->process, &j->request, a)
											: c64_compile_local(&j->request, a);
		pthread_mutex_lock(&p->lock);
		--p->active;
		j->artifact = a;
		finish(p, j, st);
	}
	pthread_mutex_unlock(&p->lock);
	c64_worker_close(&w->process);
	return nullptr;
}

static void dispose(c64_pool *p) {
	pthread_cond_destroy(&p->ready);
	pthread_cond_destroy(&p->complete);
	pthread_mutex_destroy(&p->lock);
	free(p->path);
	free(p);
}

c64_status c64_pool_open(const c64_run_config *cfg, c64_pool **out) {
	return c64_pool_create(cfg, C64_POOL_MIXED, nullptr, nullptr, out);
}
c64_status c64_pool_create(const c64_run_config *cfg, c64_pool_role role, c64_compile_fn compile,
							void *opaque, c64_pool **out) {
	if (!out || (role != C64_POOL_MIXED && role != C64_POOL_PLANNER) ||
		c64_run_config_validate(cfg) != C64_OK)
		return C64_ERR_ARGUMENT;
	*out = nullptr;
	unsigned n = cfg->compiler_workers;
	if (!n)
		n = c64_worker_count(cfg->pretranslate, c64_host_capabilities().available_cpus);
	c64_pool *p = calloc(1, sizeof(*p) + n * sizeof(worker_slot));
	if (!p)
		return C64_ERR_NOMEM;
	p->compile = compile;
	p->opaque = opaque;
	if (cfg->compiler == C64_COMPILER_PROCESS) {
		p->path = strdup(cfg->compiler_worker ? cfg->compiler_worker : "craft64-compiler-worker");
		if (!p->path) {
			free(p);
			return C64_ERR_NOMEM;
		}
	}
	pthread_mutex_init(&p->lock, nullptr);
	pthread_cond_init(&p->ready, nullptr);
	pthread_condattr_t attr;
	pthread_condattr_init(&attr);
	p->wait_clock = CLOCK_REALTIME;
#if defined(_POSIX_CLOCK_SELECTION) && _POSIX_CLOCK_SELECTION >= 0
	if (!pthread_condattr_setclock(&attr, CLOCK_MONOTONIC))
		p->wait_clock = CLOCK_MONOTONIC;
#endif
	pthread_cond_init(&p->complete, &attr);
	pthread_condattr_destroy(&attr);
	for (unsigned i = 0; i < 4; ++i)
		p->tails[i] = &p->heads[i];
#ifdef __linux__
	sigset_t block, saved;
	sigfillset(&block);
	sigdelset(&block, SIGSEGV);
	sigdelset(&block, SIGBUS);
	sigdelset(&block, SIGILL);
	sigdelset(&block, SIGFPE);
	sigdelset(&block, SIGTRAP);
	sigdelset(&block, SIGURG);
	sigdelset(&block, SIGKILL);
	sigdelset(&block, SIGSTOP);
	sigdelset(&block, 32);
	sigdelset(&block, 33);
	bool masked = pthread_sigmask(SIG_BLOCK, &block, &saved) == 0;
#endif
	for (unsigned i = 0; i < n; ++i) {
		worker_slot *w = &p->workers[i];
		w->pool = p;
		w->demand = role == C64_POOL_MIXED && n > 1 && !i;
		w->process = (c64_worker){.fd = -1, .path = p->path};
		if (pthread_create(&w->thread, nullptr, work, w)) {
#ifdef __linux__
			if (masked)
				(void)pthread_sigmask(SIG_SETMASK, &saved, nullptr);
#endif
			c64_pool_close(p);
			return C64_ERR_INTERNAL;
		}
		++p->threads;
	}
#ifdef __linux__
	if (masked)
		(void)pthread_sigmask(SIG_SETMASK, &saved, nullptr);
#endif
	*out = p;
	return C64_OK;
}
void c64_pool_close(c64_pool *p) {
	if (!p)
		return;
	pthread_mutex_lock(&p->lock);
	p->stopping = true;
	p->paused = false;
	for (unsigned i = 0; i < 4; ++i)
		while (p->heads[i]) {
			job *j = p->heads[i];
			unlink_queue(p, j);
			finish(p, j, C64_ERR_CANCELLED);
		}
	pthread_cond_broadcast(&p->ready);
	pthread_mutex_unlock(&p->lock);
	for (unsigned i = 0; i < p->threads; ++i)
		pthread_join(p->workers[i].thread, nullptr);
	pthread_mutex_lock(&p->lock);
	p->joined = true;
	bool last = !p->tickets;
	pthread_mutex_unlock(&p->lock);
	if (last)
		dispose(p);
}
bool c64_pool_prefork(c64_pool *p) {
	if (!p || p->path)
		return false;
	pthread_mutex_lock(&p->lock);
	p->paused = true;
	while (p->active)
		pthread_cond_wait(&p->complete, &p->lock);
	return true;
}
void c64_pool_postfork(c64_pool *p, bool child) {
	if (!p || child)
		return;
	p->paused = false;
	pthread_cond_broadcast(&p->ready);
	pthread_mutex_unlock(&p->lock);
}
c64_status c64_submit(c64_pool *p, const c64_frozen *r, c64_priority priority, c64_ticket **out) {
	c64_digest id, profile;
	if (!p || !r || !out || (unsigned)priority > C64_P3 ||
		c64_profile_identity(&r->profile, &profile) != C64_OK ||
		memcmp(profile.bytes, r->key.profile.bytes, 32) || c64_block_identity(&r->key, &id) != C64_OK)
		return C64_ERR_ARGUMENT;
	*out = nullptr;
	pthread_mutex_lock(&p->lock);
	unsigned b = bucket(id);
	job *j = p->buckets[b];
	while (j && memcmp(j->identity.bytes, id.bytes, 32))
		j = j->hash;
	c64_status st = C64_ERR_CAPACITY;
	if (!p->stopping && p->tickets < C64_COMPILER_TICKETS && (j || p->keys < C64_COMPILER_KEYS)) {
		bool wake = !j || (!j->running && (unsigned)priority < j->priority);
		c64_ticket *t = malloc(sizeof(*t));
		if (t && !j) {
			j = calloc(1, sizeof(*j));
			if (j) {
				j->identity = id;
				j->request = *r;
				j->hash = p->buckets[b];
				p->buckets[b] = j;
				++p->keys;
				enqueue(p, j, priority);
			}
		} else if (t && !j->running && (unsigned)priority < j->priority) {
			unlink_queue(p, j);
			enqueue(p, j, priority);
		}
		if (j && t) {
			++j->refs;
			++p->tickets;
			*t = (c64_ticket){p, j};
			*out = t;
			/* In a mixed pool a low-priority signal could wake only the
				reserved demand worker. A planner can wake any one worker. */
			if (wake && p->workers[0].demand)
				pthread_cond_broadcast(&p->ready);
			else if (wake)
				pthread_cond_signal(&p->ready);
			st = C64_OK;
		} else {
			free(t);
			st = C64_ERR_NOMEM;
		}
	}
	pthread_mutex_unlock(&p->lock);
	return st;
}
c64_status c64_ticket_wait(c64_ticket *t, int timeout_ms, const c64_artifact **out) {
	if (!t || !out || timeout_ms < -1)
		return C64_ERR_ARGUMENT;
	*out = nullptr;
	c64_pool *p = t->pool;
	struct timespec until;
	if (timeout_ms >= 0) {
		clock_gettime(p->wait_clock, &until);
		until.tv_nsec += (long)(timeout_ms % 1000) * 1000000;
		until.tv_sec += timeout_ms / 1000 + until.tv_nsec / 1000000000;
		until.tv_nsec %= 1000000000;
	}
	pthread_mutex_lock(&p->lock);
	int err = 0;
	while (t->work && !t->work->done && !err)
		err = timeout_ms < 0 ? pthread_cond_wait(&p->complete, &p->lock)
							: pthread_cond_timedwait(&p->complete, &p->lock, &until);
	c64_status st = !t->work           ? C64_ERR_CANCELLED
					: t->work->done    ? t->work->status
					: err == ETIMEDOUT ? C64_ERR_TIMEOUT
										: C64_ERR_INTERNAL;
	if (st == C64_OK)
		*out = t->work->artifact;
	pthread_mutex_unlock(&p->lock);
	return st;
}
static void detach(c64_ticket *t) {
	job *j = t->work;
	if (j && !--j->refs) {
		if (j->done) {
			free(j->artifact);
			free(j);
		} else if (!j->running) {
			unlink_queue(t->pool, j);
			finish(t->pool, j, C64_ERR_CANCELLED);
		}
	}
	t->work = nullptr;
}
void c64_ticket_cancel(c64_ticket *t) {
	if (!t)
		return;
	pthread_mutex_lock(&t->pool->lock);
	/* A completed ticket pins its borrowed result until release. */
	if (t->work && !t->work->done)
		detach(t);
	pthread_cond_broadcast(&t->pool->complete);
	pthread_mutex_unlock(&t->pool->lock);
}
void c64_ticket_release(c64_ticket *t) {
	if (!t)
		return;
	c64_pool *p = t->pool;
	pthread_mutex_lock(&p->lock);
	detach(t);
	--p->tickets;
	bool last = p->joined && !p->tickets;
	pthread_mutex_unlock(&p->lock);
	free(t);
	if (last)
		dispose(p);
}
