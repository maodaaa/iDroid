// SPDX-License-Identifier: GPL-3.0-or-later

// Host regression tests and microbenchmarks for GPU IPC batching (kernel/gpu_link.h),
// display swapchain policy (gpu/host/display_policy.hpp), and the reusable release-fence
// waiter pool (app/jni/release_pool.h).
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include "../../app/jni/release_pool.h"
#include "../../gpu/host/display_policy.hpp"
#include "../../kernel/gpu_link.h"

using namespace idroid;

static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

static int64_t now_ns() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

static void test_unname_batching() {
  // 1. Exact chunking boundaries: 0, 1, 16, 17, 64 ports.
  auto count_batches = [](size_t n) {
    std::vector<uint64_t> ids(n);
    for (size_t i = 0; i < n; ++i) ids[i] = i + 100;
    std::vector<uint64_t> seen;
    size_t batches = 0;
    bool ok = gpulink::send_unname_batches(ids.data(), ids.size(), [&](const uint64_t* p, uint32_t c) {
      ++batches;
      if (c == 0 || c > gpulink::kScalars) return false;
      for (uint32_t i = 0; i < c; ++i) seen.push_back(p[i]);
      return true;
    });
    return std::pair<bool, size_t>{ok && seen == ids, batches};
  };
  check(count_batches(0) == std::pair<bool, size_t>(true, 0), "0 dead ports send 0 batches");
  check(count_batches(1) == std::pair<bool, size_t>(true, 1), "1 dead port sends 1 batch");
  check(count_batches(16) == std::pair<bool, size_t>(true, 1), "16 dead ports fit in 1 batch");
  check(count_batches(17) == std::pair<bool, size_t>(true, 2), "17 dead ports split into 2 batches");
  check(count_batches(64) == std::pair<bool, size_t>(true, 4), "64 dead ports collapse to 4 batches (16x fewer)");

  // 2. Real AF_UNIX packet round-trip benchmark + correctness check.
  int sv[2];
#ifdef SOCK_SEQPACKET
  int sock_type = SOCK_SEQPACKET;
  if (socketpair(AF_UNIX, sock_type, 0, sv) != 0) {
    sock_type = SOCK_DGRAM;
    if (socketpair(AF_UNIX, sock_type, 0, sv) != 0) {
      check(false, "socketpair created");
      return;
    }
  }
#else
  if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) {
    check(false, "socketpair created");
    return;
  }
#endif

  std::atomic<uint64_t> server_packets{0};
  std::atomic<uint64_t> server_ports{0};
  std::thread server([&] {
    for (;;) {
      gpulink::Request rq{};
      ssize_t n = recv(sv[1], &rq, sizeof rq, 0);
      if (n <= 0 || rq.op == 0) break;
      server_packets.fetch_add(1, std::memory_order_relaxed);
      server_ports.fetch_add(rq.scalars_in, std::memory_order_relaxed);
      gpulink::Reply rp{};
      rp.result = 0;
      (void)send(sv[1], &rp, sizeof rp, 0);
    }
  });

  constexpr int kRounds = 200;
  constexpr int kPortsPerBurst = 64;
  std::vector<uint64_t> names(kPortsPerBurst);
  int64_t t0 = now_ns();
  for (int r = 0; r < kRounds; ++r) {
    for (int i = 0; i < kPortsPerBurst; ++i) names[i] = static_cast<uint64_t>(r * 1000 + i + 1);
    gpulink::send_unname_batches(names.data(), names.size(), [&](const uint64_t* chunk, uint32_t n) {
      gpulink::Request rq{};
      rq.magic = gpulink::kMagic;
      rq.op = gpulink::kEventUnname;
      rq.scalars_in = n;
      for (uint32_t i = 0; i < n; ++i) rq.in[i] = chunk[i];
      gpulink::Reply rp{};
      if (send(sv[0], &rq, sizeof rq, 0) != static_cast<ssize_t>(sizeof rq)) return false;
      return recv(sv[0], &rp, sizeof rp, 0) == static_cast<ssize_t>(sizeof rp);
    });
  }
  int64_t dt_ns = now_ns() - t0;
  gpulink::Request stop{};
  (void)send(sv[0], &stop, sizeof stop, 0);
  server.join();
  close(sv[0]);
  close(sv[1]);

  check(server_packets.load() == static_cast<uint64_t>(kRounds * 4),
        "200x64 unname burst uses 800 batched packets instead of 12800");
  check(server_ports.load() == static_cast<uint64_t>(kRounds * kPortsPerBurst),
        "all 12800 unnamed ports delivered intact");
  printf("BENCH AFTER unname_burst (200x64 ports): packets=%llu ports=%llu total=%.2f ms (%.2f us/burst)\n",
         (unsigned long long)server_packets.load(), (unsigned long long)server_ports.load(),
         dt_ns / 1e6, dt_ns / 1e3 / kRounds);
}

static void test_display_policy() {
  using namespace idroid::display_policy;
  const uint64_t overlay = kUsageGpuSampledImage | kUsageComposerOverlay;
  const uint64_t linear_safe = kUsageGpuFramebuffer | kUsageGpuSampledImage | kUsageCpuReadOften;

  check(buffer_usage(false, false) == overlay, "non-PanVK uses COMPOSER_OVERLAY");
  check(buffer_usage(true, false) == linear_safe, "PanVK safe mode uses linear CPU_READ_OFTEN");
  check(buffer_usage(true, true) == overlay, "PanVK overlay mode uses COMPOSER_OVERLAY");

  check(image_count(false, nullptr) == 8, "non-PanVK defaults to 8 swapchain images");
  check(image_count(true, nullptr) == 5, "PanVK defaults to tighter 5 swapchain images");
  check(image_count(true, "4") == 4, "IDROID_DISPLAY_IMAGES=4 overrides image count");
  check(image_count(true, "1") == 3, "IDROID_DISPLAY_IMAGES clamps below 3");
  check(image_count(true, "32") == 8, "IDROID_DISPLAY_IMAGES clamps above 8");
  check(image_count(true, "bogus") == 5, "invalid IDROID_DISPLAY_IMAGES keeps default");

  check(!wait_acquire_fence_in_host(false, false), "non-PanVK forwards acquire fence to SurfaceFlinger");
  check(wait_acquire_fence_in_host(true, false), "PanVK safe mode polls acquire fence in host");
  check(!wait_acquire_fence_in_host(true, true),
        "PanVK CSF async fence mode forwards real KCPU fence directly to SurfaceFlinger");

  const uint64_t ram_bytes = static_cast<uint64_t>(image_count(true, nullptr)) * 1220ULL * 2712ULL * 4ULL;
  printf("BENCH AFTER display_swapchain (PanVK 1220x2712): images=%d ram=%.1f MiB acquire_fence_poll_on_cpu=no\n",
         image_count(true, nullptr), ram_bytes / (1024.0 * 1024.0));
}

struct PoolTestState {
  std::mutex lock;
  std::set<uint32_t> acked;
  std::atomic<int> ack_count{0};
  std::atomic<int> abort_count{0};
  std::atomic<int> eagain_left{0};
};

static int test_ack_cb(void* ctx, uint32_t gen, uint32_t seq, int fence) {
  (void)gen;
  (void)fence;
  auto* st = static_cast<PoolTestState*>(ctx);
  int left = st->eagain_left.load(std::memory_order_relaxed);
  while (left > 0 && !st->eagain_left.compare_exchange_weak(left, left - 1)) {}
  if (left > 0) return EAGAIN;
  {
    std::lock_guard<std::mutex> hold(st->lock);
    st->acked.insert(seq);
  }
  st->ack_count.fetch_add(1, std::memory_order_release);
  return 0;
}

static void test_abort_cb(void* ctx, uint32_t gen, uint32_t seq) {
  (void)gen;
  (void)seq;
  static_cast<PoolTestState*>(ctx)->abort_count.fetch_add(1, std::memory_order_release);
}

static void test_release_pool() {
  PoolTestState st;
  ReleasePool pool;
  release_pool_init(&pool, test_ack_cb, test_abort_cb, &st);

  int sv[2];
  if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) {
    check(false, "release pool socketpair");
    return;
  }

  // 1. Delayed fence: must NOT acknowledge before fence signals.
  int delay_pipe[2];
  if (pipe(delay_pipe) != 0) {
    check(false, "delay pipe");
    return;
  }
  int dup_sock = dup(sv[0]);
  check(release_pool_enqueue(&pool, 1, 999, dup_sock, delay_pipe[0]) == 0, "delayed fence enqueued");
  usleep(5000);
  check(st.ack_count.load(std::memory_order_acquire) == 0, "delayed fence does not ack before signal");
  char sig = 1;
  (void)write(delay_pipe[1], &sig, 1);
  close(delay_pipe[1]);
  for (int i = 0; i < 200 && st.ack_count.load(std::memory_order_acquire) < 1; ++i) usleep(1000);
  check(st.ack_count.load(std::memory_order_acquire) == 1, "delayed fence acks once signaled");

  // 2. EAGAIN retry path: first ack returns EAGAIN, pool retries via POLLOUT and succeeds.
  st.eagain_left.store(1, std::memory_order_relaxed);
  int retry_pipe[2];
  if (pipe(retry_pipe) == 0) {
    (void)write(retry_pipe[1], &sig, 1);
    close(retry_pipe[1]);
    check(release_pool_enqueue(&pool, 1, 1000, dup(sv[0]), retry_pipe[0]) == 0, "EAGAIN retry fence enqueued");
    for (int i = 0; i < 200 && st.ack_count.load(std::memory_order_acquire) < 2; ++i) usleep(1000);
    check(st.ack_count.load(std::memory_order_acquire) == 2 && st.eagain_left.load() == 0,
          "EAGAIN triggers POLLOUT retry and delivers ack");
  }

  // 3. 200-frame benchmark: verifies single reused worker thread (threads_created == 1).
  st.ack_count.store(0, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> hold(st.lock);
    st.acked.clear();
  }
  constexpr int kFrames = 200;
  int64_t t0 = now_ns();
  for (int i = 0; i < kFrames; ++i) {
    int pfd[2];
    if (pipe(pfd) != 0) break;
    (void)write(pfd[1], &sig, 1);
    close(pfd[1]);
    // Backpressure if >24 are simultaneously in flight (real display has at most 8).
    while (i - st.ack_count.load(std::memory_order_acquire) >= 24) usleep(50);
    if (release_pool_enqueue(&pool, 1, static_cast<uint32_t>(i + 1), dup(sv[0]), pfd[0]) != 0) {
      check(false, "enqueue frame in pool");
      break;
    }
  }
  for (int i = 0; i < 1000 && st.ack_count.load(std::memory_order_acquire) < kFrames; ++i) usleep(100);
  int64_t dt_ns = now_ns() - t0;

  check(st.ack_count.load(std::memory_order_acquire) == kFrames, "all 200 deferred frames acknowledged");
  check(pool.threads_created == 1, "reusable release pool spawns exactly 1 thread for 200 frames");
  check(st.abort_count.load() == 0, "zero spurious aborts");
  printf("BENCH AFTER defer_release (200 frames): threads_created=%llu total=%.2f ms (%.2f us/frame)\n",
         (unsigned long long)pool.threads_created, dt_ns / 1e6, dt_ns / 1e3 / kFrames);

  release_pool_stop_and_join(&pool);
  close(sv[0]);
  close(sv[1]);
}

int main() {
  test_unname_batching();
  test_display_policy();
  test_release_pool();
  if (failures) {
    fprintf(stderr, "%d failed\n", failures);
    return 1;
  }
  printf("all passed\n");
  return 0;
}
