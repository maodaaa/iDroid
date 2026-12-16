// SPDX-License-Identifier: GPL-3.0-or-later

// Reusable single-thread poll pool for deferred SurfaceFlinger buffer release fences.
// Replaces per-frame pthread_create() in app/jni/display.c with one lazy worker thread
// multiplexing all pending release fds + a self-pipe wakeup.
#ifndef IDROID_RELEASE_POOL_H
#define IDROID_RELEASE_POOL_H

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#ifndef POLLRDHUP
#define POLLRDHUP 0
#endif

#ifdef __cplusplus
extern "C" {
#endif

enum { kReleasePoolSlots = 32 };

typedef int (*ReleasePoolAckFn)(void* ctx, uint32_t generation, uint32_t seq, int fence);
typedef void (*ReleasePoolAbortFn)(void* ctx, uint32_t generation, uint32_t seq);

struct ReleasePoolSlot {
  int active;
  uint32_t generation;
  uint32_t seq;
  int sock_fd;
  int fence_fd;
  int wait_write;
};

struct ReleasePool {
  pthread_mutex_t lock;
  int wake_r;
  int wake_w;
  int started;
  int stopping;
  uint64_t threads_created;
  pthread_t worker;
  ReleasePoolAckFn ack_fn;
  ReleasePoolAbortFn abort_fn;
  void* ctx;
  struct ReleasePoolSlot slots[kReleasePoolSlots];
};

static inline void release_pool_init(struct ReleasePool* pool, ReleasePoolAckFn ack_fn,
                                     ReleasePoolAbortFn abort_fn, void* ctx) {
  memset(pool, 0, sizeof *pool);
  pthread_mutex_init(&pool->lock, NULL);
  pool->wake_r = -1;
  pool->wake_w = -1;
  pool->ack_fn = ack_fn;
  pool->abort_fn = abort_fn;
  pool->ctx = ctx;
  for (int i = 0; i < kReleasePoolSlots; ++i) {
    pool->slots[i].sock_fd = -1;
    pool->slots[i].fence_fd = -1;
  }
}

static inline void release_pool_set_nonblock_cloexec(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0) (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  int fdflags = fcntl(fd, F_GETFD, 0);
  if (fdflags >= 0) (void)fcntl(fd, F_SETFD, fdflags | FD_CLOEXEC);
}

static inline void release_pool_wake_locked(struct ReleasePool* pool) {
  if (pool->wake_w >= 0) {
    char b = 1;
    ssize_t n = write(pool->wake_w, &b, 1);
    (void)n;
  }
}

static inline void release_pool_drop_slot_locked(struct ReleasePoolSlot* s) {
  if (s->fence_fd >= 0) close(s->fence_fd);
  if (s->sock_fd >= 0) close(s->sock_fd);
  s->fence_fd = -1;
  s->sock_fd = -1;
  s->wait_write = 0;
  s->active = 0;
}

static void* release_pool_thread(void* arg) {
  struct ReleasePool* pool = (struct ReleasePool*)arg;
  const short closed = POLLRDHUP | POLLHUP | POLLERR | POLLNVAL;

  for (;;) {
    struct pollfd pfds[1 + 2 * kReleasePoolSlots];
    int slot_idx[kReleasePoolSlots];
    int sock_pfd[kReleasePoolSlots];
    int fence_pfd[kReleasePoolSlots];
    int active_count = 0;
    nfds_t nfds = 0;

    pthread_mutex_lock(&pool->lock);
    pfds[nfds].fd = pool->wake_r;
    pfds[nfds].events = POLLIN;
    pfds[nfds].revents = 0;
    ++nfds;

    for (int i = 0; i < kReleasePoolSlots; ++i) {
      struct ReleasePoolSlot* s = &pool->slots[i];
      if (!s->active) continue;
      slot_idx[active_count] = i;
      sock_pfd[active_count] = (int)nfds;
      pfds[nfds].fd = s->sock_fd;
      pfds[nfds].events = POLLRDHUP | (s->wait_write ? POLLOUT : 0);
      pfds[nfds].revents = 0;
      ++nfds;

      if (!s->wait_write && s->fence_fd >= 0) {
        fence_pfd[active_count] = (int)nfds;
        pfds[nfds].fd = s->fence_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        ++nfds;
      } else {
        fence_pfd[active_count] = -1;
      }
      ++active_count;
    }
    const int stopping = pool->stopping;
    pthread_mutex_unlock(&pool->lock);

    if (stopping && active_count == 0) break;

    int ready;
    do ready = poll(pfds, nfds, -1);
    while (ready < 0 && errno == EINTR);
    if (ready < 0) continue;

    if (pfds[0].revents & POLLIN) {
      char drain[64];
      while (read(pool->wake_r, drain, sizeof drain) > 0) {}
    }

    for (int k = 0; k < active_count; ++k) {
      const short srev = pfds[sock_pfd[k]].revents;
      const short frev = fence_pfd[k] >= 0 ? pfds[fence_pfd[k]].revents : 0;
      if (!srev && !frev) continue;

      const int idx = slot_idx[k];
      uint32_t gen = 0, seq = 0;
      int do_abort = 0, do_ack = 0, do_drop = 0;

      pthread_mutex_lock(&pool->lock);
      struct ReleasePoolSlot* s = &pool->slots[idx];
      if (!s->active) {
        pthread_mutex_unlock(&pool->lock);
        continue;
      }
      gen = s->generation;
      seq = s->seq;
      if (srev & closed) {
        release_pool_drop_slot_locked(s);
        do_drop = 1;
      } else if ((frev & POLLIN) || (srev & POLLOUT)) {
        do_ack = 1;
      } else if (frev & (POLLERR | POLLHUP | POLLNVAL)) {
        release_pool_drop_slot_locked(s);
        do_abort = 1;
      }
      pthread_mutex_unlock(&pool->lock);

      if (do_drop) continue;
      if (do_abort) {
        if (pool->abort_fn) pool->abort_fn(pool->ctx, gen, seq);
        continue;
      }
      if (do_ack) {
        const int err = pool->ack_fn ? pool->ack_fn(pool->ctx, gen, seq, -1) : 0;
        pthread_mutex_lock(&pool->lock);
        if (s->active && s->generation == gen && s->seq == seq) {
          if (err == EAGAIN) {
            if (s->fence_fd >= 0) {
              close(s->fence_fd);
              s->fence_fd = -1;
            }
            s->wait_write = 1;
          } else {
            release_pool_drop_slot_locked(s);
          }
        }
        pthread_mutex_unlock(&pool->lock);
      }
    }
  }
  return NULL;
}

// Takes ownership of both sock_fd (dup'd client fd) and fence_fd (>= 0 or -1).
// Returns 0 on success, -1 on failure (closing both fds on failure).
static inline int release_pool_enqueue(struct ReleasePool* pool, uint32_t generation, uint32_t seq,
                                       int sock_fd, int fence_fd) {
  pthread_mutex_lock(&pool->lock);
  if (pool->stopping) {
    pthread_mutex_unlock(&pool->lock);
    if (fence_fd >= 0) close(fence_fd);
    if (sock_fd >= 0) close(sock_fd);
    return -1;
  }
  if (!pool->started) {
    int pfd[2];
    if (pipe(pfd) != 0) {
      pthread_mutex_unlock(&pool->lock);
      if (fence_fd >= 0) close(fence_fd);
      if (sock_fd >= 0) close(sock_fd);
      return -1;
    }
    release_pool_set_nonblock_cloexec(pfd[0]);
    release_pool_set_nonblock_cloexec(pfd[1]);
    pool->wake_r = pfd[0];
    pool->wake_w = pfd[1];
    if (pthread_create(&pool->worker, NULL, release_pool_thread, pool) != 0) {
      close(pool->wake_r);
      close(pool->wake_w);
      pool->wake_r = pool->wake_w = -1;
      pthread_mutex_unlock(&pool->lock);
      if (fence_fd >= 0) close(fence_fd);
      if (sock_fd >= 0) close(sock_fd);
      return -1;
    }
    pool->started = 1;
    pool->threads_created++;
  }
  int free_idx = -1;
  for (int i = 0; i < kReleasePoolSlots; ++i) {
    if (!pool->slots[i].active) {
      free_idx = i;
      break;
    }
  }
  if (free_idx < 0) {
    pthread_mutex_unlock(&pool->lock);
    if (fence_fd >= 0) close(fence_fd);
    if (sock_fd >= 0) close(sock_fd);
    return -1;
  }
  struct ReleasePoolSlot* s = &pool->slots[free_idx];
  s->active = 1;
  s->generation = generation;
  s->seq = seq;
  s->sock_fd = sock_fd;
  s->fence_fd = fence_fd;
  s->wait_write = (fence_fd < 0);
  release_pool_wake_locked(pool);
  pthread_mutex_unlock(&pool->lock);
  return 0;
}

static inline void release_pool_stop_and_join(struct ReleasePool* pool) {
  pthread_mutex_lock(&pool->lock);
  if (!pool->started) {
    pthread_mutex_unlock(&pool->lock);
    return;
  }
  pool->stopping = 1;
  release_pool_wake_locked(pool);
  pthread_mutex_unlock(&pool->lock);
  pthread_join(pool->worker, NULL);
  pthread_mutex_lock(&pool->lock);
  for (int i = 0; i < kReleasePoolSlots; ++i) {
    if (pool->slots[i].active) release_pool_drop_slot_locked(&pool->slots[i]);
  }
  if (pool->wake_r >= 0) close(pool->wake_r);
  if (pool->wake_w >= 0) close(pool->wake_w);
  pool->wake_r = pool->wake_w = -1;
  pool->started = 0;
  pool->stopping = 0;
  pthread_mutex_unlock(&pool->lock);
}

#ifdef __cplusplus
}
#endif

#endif  // IDROID_RELEASE_POOL_H
