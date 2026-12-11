/* Copyright (c) 2007-2009 Antony Dovgal <tony@daylessday.org>
 * Copyright (c) 2025 Oleg Ekhlakov <subspam@mail.ru>
 *    Modified for MySQL 8.0/8.4 compatibility.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
*/

#include <poll.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <atomic>
#include <new>
#include <span>
#include <vector>

#include "pinba.h"
#include "pinba_dictionary.h"
#include "pinba_lmap.h"
#include "pinba_logging_modern.h"
#include "pinba_map.h"
#include "pinba_monitoring_modern.h"
#include "pinba_request_validation.h"
#include "pinba_runtime.h"
#include "pinba_test_hooks.h"

#ifdef PINBA_ENGINE_HAVE_PTHREAD_SETAFFINITY_NP
#ifdef __FreeBSD__
#include <pthread_np.h>
typedef cpuset_t pinba_cpu_set_t;
#else
typedef cpu_set_t pinba_cpu_set_t;
#endif
#endif

#ifdef PINBA_ENGINE_VCS_DATE

static struct pinba_version_info version_info[] __attribute__((used)) = {
    "VCS date: " PINBA_ENGINE_VCS_DATE, "VCS branch: " PINBA_ENGINE_VCS_BRANCH,
    "VCS full hash: " PINBA_ENGINE_VCS_FULL_HASH, "VCS short hash: " PINBA_ENGINE_VCS_SHORT_HASH,
    "VCS WC modified: " PINBA_ENGINE_VCS_WC_MODIFIED};

#else

static struct pinba_version_info version_info[] __attribute__((used)) = {
    {"VCS date: not available", "VCS branch: not available", "VCS full hash: not available",
     "VCS short hash: not available", "VCS WC modified: not available"}};

#endif

pinba_timeval null_timeval = {0, 0};
static pthread_t data_thread;
static pthread_t *collector_threads;
static pthread_t stats_thread;

static struct {
  size_t collectors_started = 0;
  bool data_started = false;
  bool stats_started = false;
  bool share_mutex_initialized = false;
  pthread_rwlock_t *locks[9]{};
  size_t locks_initialized = 0;
} lifecycle;

static std::atomic<uint32_t> kernel_drop_cursor{0};

struct pinba_control_buffer {
  alignas(cmsghdr) unsigned char bytes[CMSG_SPACE(sizeof(uint32_t))]{};
};

static void pinba_udp_kernel_sample(msghdr &message) {
#ifdef SO_RXQ_OVFL
  for (auto *control = CMSG_FIRSTHDR(&message); control; control = CMSG_NXTHDR(&message, control)) {
    if (control->cmsg_level != SOL_SOCKET || control->cmsg_type != SO_RXQ_OVFL ||
        control->cmsg_len < CMSG_LEN(sizeof(uint32_t)))
      continue;
    uint32_t current;
    memcpy(&current, CMSG_DATA(control), sizeof(current));
    uint32_t previous = kernel_drop_cursor.load(std::memory_order_relaxed);
    for (;;) {
      const uint32_t delta = current - previous;
      if (delta == 0 || delta > UINT32_MAX / 2) break;
      if (kernel_drop_cursor.compare_exchange_weak(previous, current, std::memory_order_relaxed)) {
        pinba_count(pinba_metric::udp_kernel_drops, delta);
        break;
      }
    }
  }
#else
  (void)message;
#endif
}

static inline void pinba_udp_record_receive(std::size_t packets) {
  pinba_count(pinba_metric::udp_received, packets);
}
static inline void pinba_udp_record_drop(std::size_t packets) {
  pinba_count(pinba_metric::udp_queue_drops, packets);
}
static inline void pinba_udp_record_decode_error() { pinba_count(pinba_metric::udp_decode_errors); }

static void pinba_log_udp_metrics_periodically() {
  static std::atomic<time_t> last_log_time{0};
  const time_t now = time(nullptr);
  time_t expected = last_log_time.load(std::memory_order_relaxed);
  if (now - expected < 60) {
    return;
  }
  if (!last_log_time.compare_exchange_strong(expected, now, std::memory_order_relaxed)) {
    return;
  }

  const auto received = pinba_count_get(pinba_metric::udp_received);
  const auto dropped = pinba_count_get(pinba_metric::udp_queue_drops);
  const auto decode_errors = pinba_count_get(pinba_metric::udp_decode_errors);

  pinba_error(P_NOTICE, "UDP collector metrics: received=%llu dropped=%llu decode_errors=%llu",
              (unsigned long long)received, (unsigned long long)dropped,
              (unsigned long long)decode_errors);
}

static void pinba_log_report_metrics_periodically() {
  static std::atomic<time_t> last_log_time{0};
  const time_t now = time(nullptr);
  time_t expected = last_log_time.load(std::memory_order_relaxed);
  if (now - expected < 60) {
    return;
  }
  if (!last_log_time.compare_exchange_strong(expected, now, std::memory_order_relaxed)) {
    return;
  }

  const pinba_tag_metrics_snapshot metrics = pinba_tag_metrics_get();
  pinba_error(P_NOTICE, "Report metrics: tags_created=%llu tags_reused=%llu",
              (unsigned long long)metrics.tags_created, (unsigned long long)metrics.tags_reused);
}

int pinba_get_time_interval() /* {{{ */
{
  pinba_pool *p = &D->request_pool;
  time_t start, end, res;

  if (p->in != p->out) {
    /* take the first and the last records and compute their time difference */
    start = REQ_POOL(p)[p->out].time.tv_sec;
    if (p->in > 0) {
      end = REQ_POOL(p)[p->in - 1].time.tv_sec;
    } else {
      end = REQ_POOL(p)[p->size - 1].time.tv_sec;
    }

    res = end - start;
    if (res <= 0) {
      /* zero is ok, but negative value is definitely a sign of a problem */
      if (res < 0) {
        pinba_error(P_ERROR, "internal error: negative time_interval %ld", (long)res);
      }
      return 1;
    }
    return res;
  } else {
    /* empty pool, return 1 second just for user convenience */
    return 1;
  }
}
/* }}} */

int pinba_get_processors_number(void) /* {{{ */
{
  long res = 0;

#if defined(PINBA_ENGINE_HAVE_SYSCONF) && defined(_SC_NPROCESSORS_ONLN)
  res = sysconf(_SC_NPROCESSORS_ONLN);
#endif

  return res;
}
/* }}} */

int pinba_collector_init(const pinba_daemon_settings &settings) /* {{{ */
{
  size_t i;
  int cpu_cnt;
  pthread_rwlockattr_t attr;

  if (settings.port < 0 || settings.port >= 65536) {
    pinba_error(P_ERROR, "port number is invalid (%d)", settings.port);
    return P_FAILURE;
  }

  if (settings.temp_pool_size < 10) {
    pinba_error(P_ERROR, "temp_pool_size is too small (%zd)", settings.temp_pool_size);
    return P_FAILURE;
  }

  if (settings.request_pool_size < 10) {
    pinba_error(P_ERROR, "request_pool_size is too small (%zd)", settings.request_pool_size);
    return P_FAILURE;
  }

  pinba_debug("initializing collector");

  if (D) {
    return P_FAILURE;
  }
  lifecycle = {};
  pinba_runtime_reset();
  kernel_drop_cursor.store(0);
  D = new (std::nothrow) pinba_daemon{};
  if (!D) {
    return P_FAILURE;
  }
  D->settings = settings;
  bool attr_initialized = false;
  const auto fail = [&] {
    if (attr_initialized) {
      pthread_rwlockattr_destroy(&attr);
    }
    pinba_collector_shutdown();
    return P_FAILURE;
  };
  unsigned char snapshot_random[16];
  FILE *random_file = fopen("/dev/urandom", "rb");
  if (random_file != nullptr) {
    const size_t bytes = fread(snapshot_random, 1, sizeof(snapshot_random), random_file);
    fclose(random_file);
    if (bytes == sizeof(snapshot_random)) {
      for (size_t n = 0; n < sizeof(snapshot_random); ++n) {
        snprintf(D->snapshot_instance + n * 2, 3, "%02x", snapshot_random[n]);
      }
    }
  }

  if (pthread_rwlockattr_init(&attr) != 0) {
    return fail();
  }
  attr_initialized = true;
#ifdef __USE_UNIX98
  pthread_rwlockattr_setkind_np(&attr, PTHREAD_RWLOCK_PREFER_READER_NP);
#endif
  if (pthread_mutex_init(&D->share_mutex, nullptr) != 0) {
    return fail();
  }
  lifecycle.share_mutex_initialized = true;
  pthread_rwlock_t *locks[] = {
      &D->collector_lock,    &D->timer_lock,       &D->data_lock,
      &D->words_lock,        &D->tag_reports_lock, &D->rtag_reports_lock,
      &D->base_reports_lock, &D->stats_lock,       &D->per_thread_pools_lock};
  for (auto *lock : locks) {
    if (pthread_rwlock_init(lock, &attr) != 0) {
      return fail();
    }
    lifecycle.locks[lifecycle.locks_initialized++] = lock;
  }
  pthread_rwlockattr_destroy(&attr);
  attr_initialized = false;

  D->shutdown_event_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (D->shutdown_event_fd < 0) return fail();

  if (pinba_pool_init(&D->request_pool, settings.request_pool_size, sizeof(pinba_stats_record), 0,
                      0 /* won't grow it anyway */, pinba_request_pool_dtor,
                      (char *)"request pool") != P_SUCCESS) {
    pinba_error(P_ERROR, "failed to initialize request pool (%d elements). not enough memory?",
                settings.request_pool_size);
    return fail();
  }

  if (pinba_test_init_failure("request_pool")) return fail();

  if (pinba_pool_init(&D->timer_pool, settings.timer_pool_size, sizeof(pinba_timer_record), 0,
                      PINBA_TIMER_POOL_GROW_SIZE, pinba_timer_pool_dtor,
                      (char *)"timer pool") != P_SUCCESS) {
    pinba_error(P_ERROR, "failed to initialize timer pool (%d elements). not enough memory?",
                settings.timer_pool_size);
    return fail();
  }

  if (pinba_test_init_failure("timer_pool")) return fail();
  D->timertags_cnt = 0;

  D->settings = settings;

  cpu_cnt = pinba_get_processors_number();
  if (cpu_cnt <= 1) {
    cpu_cnt = PINBA_THREAD_POOL_DEFAULT_SIZE;
  }
  cpu_cnt = std::min(cpu_cnt, MAXT_IN_POOL);
  D->thread_pool = th_pool_create(cpu_cnt);
  if (!D->thread_pool || pinba_test_init_failure("thread_pool")) {
    return fail();
  }

#ifdef PINBA_ENGINE_HAVE_PTHREAD_SETAFFINITY_NP
  int cpu_num = 0;
  for (i = 0; i < D->thread_pool->size;
       i++, cpu_num = (cpu_num == (cpu_cnt - 1)) ? 0 : cpu_num + 1) {
    pinba_cpu_set_t mask;

    CPU_ZERO(&mask);
    CPU_SET(cpu_num, &mask);
    pthread_setaffinity_np(D->thread_pool->threads[i].native_handle(), sizeof(mask), &mask);
  }
#endif

  D->per_thread_request_pool[0] = (pinba_pool *)calloc(cpu_cnt, sizeof(pinba_pool));
  D->per_thread_request_pool[1] = (pinba_pool *)calloc(cpu_cnt, sizeof(pinba_pool));
  if (!D->per_thread_request_pool[0] || !D->per_thread_request_pool[1]) {
    pinba_error(P_ERROR, "failed to allocate per_thread_request_pool structs. not enough memory?");
    return fail();
  }

  D->per_thread_tmp_pool = (pinba_pool *)calloc(cpu_cnt, sizeof(pinba_pool));
  if (!D->per_thread_tmp_pool) {
    pinba_error(P_ERROR, "failed to allocate per_thread_tmp_pool. not enough memory?");
    return fail();
  }

  for (i = 0; i < (size_t)cpu_cnt; i++) {
    char name[PINBA_POOL_NAME_SIZE];

    sprintf(name, "per_thread_request_pool[0][%zu]", i);
    if (pinba_pool_init(D->per_thread_request_pool[0] + i, settings.temp_pool_size,
                        sizeof(Pinba__Request *), settings.temp_pool_size_limit, 0,
                        pinba_per_thread_request_pool_dtor, name) != P_SUCCESS) {
      return fail();
    }

    sprintf(name, "per_thread_request_pool[1][%zu]", i);
    if (pinba_pool_init(D->per_thread_request_pool[1] + i, settings.temp_pool_size,
                        sizeof(Pinba__Request *), settings.temp_pool_size_limit, 0,
                        pinba_per_thread_request_pool_dtor, name) != P_SUCCESS) {
      return fail();
    }

    sprintf(name, "per_thread_tmp_pool[%zu]", i);
    if (pinba_pool_init(D->per_thread_tmp_pool + i, settings.temp_pool_size,
                        sizeof(pinba_stats_record_ex), settings.temp_pool_size_limit, 0,
                        pinba_per_thread_tmp_pool_dtor, name) != P_SUCCESS) {
      return fail();
    }
  }

  if (pinba_test_init_failure("staging_pools")) return fail();
  D->current_read_pool = D->per_thread_request_pool[0];
  D->current_write_pool = D->per_thread_request_pool[1];

  D->tag.table = pinba_lmap_create();
  if (!D->tag.table) {
    return fail();
  }
  D->collector_socket = pinba_socket_open(D->settings.address, D->settings.port);
  if (!D->collector_socket || pinba_test_init_failure("socket")) {
    return fail();
  }

  collector_threads = (pthread_t *)calloc(cpu_cnt, sizeof(pthread_t));
  if (!collector_threads) {
    pinba_error(P_ERROR, "out of memory");
    return fail();
  }

  for (i = 0; i < (size_t)cpu_cnt; i++) {
    if (pthread_create(&collector_threads[i], nullptr, pinba_collector_main, (void *)i)) {
      return fail();
    }
    lifecycle.collectors_started++;
    if (pinba_test_init_failure("collector_thread")) return fail();

#ifdef PINBA_ENGINE_HAVE_PTHREAD_SETAFFINITY_NP
    {
      pinba_cpu_set_t mask;

      CPU_ZERO(&mask);
      CPU_SET(i, &mask);
      pthread_setaffinity_np(collector_threads[i], sizeof(mask), &mask);
    }
#endif
  }

  if (pthread_create(&data_thread, nullptr, pinba_data_main, nullptr)) {
    return fail();
  }

  lifecycle.data_started = true;
  if (pinba_test_init_failure("data_thread")) return fail();
  if (pthread_create(&stats_thread, nullptr, pinba_stats_main, nullptr)) {
    return fail();
  }
  lifecycle.stats_started = true;
  if (pinba_test_init_failure("stats_thread")) return fail();

#ifdef PINBA_ENGINE_HAVE_PTHREAD_SETAFFINITY_NP
  {
    pinba_cpu_set_t mask;

    CPU_ZERO(&mask);
    CPU_SET(settings.cpu_start + 1, &mask);
    pthread_setaffinity_np(data_thread, sizeof(mask), &mask);

    CPU_ZERO(&mask);
    CPU_SET(settings.cpu_start + 2, &mask);
    pthread_setaffinity_np(stats_thread, sizeof(mask), &mask);
  }
#endif

  while (D->workers_ready.load() < static_cast<unsigned int>(cpu_cnt + 2) &&
         !D->in_shutdown.load()) {
    usleep(1000);
  }
  if (D->in_shutdown.load()) {
    return fail();
  }
  return P_SUCCESS;
}
/* }}} */

void pinba_request_shutdown() {
  D->in_shutdown.store(true);
  if (D->shutdown_event_fd >= 0) {
    const uint64_t signal = 1;
    while (write(D->shutdown_event_fd, &signal, sizeof(signal)) < 0 && errno == EINTR) {
    }
  }
}

void pinba_wait_for_shutdown(int64_t microseconds) {
  if (D->in_shutdown.load() || microseconds <= 0) return;
  pollfd event{D->shutdown_event_fd, POLLIN, 0};
  const int timeout = static_cast<int>(std::min<int64_t>((microseconds + 999) / 1000, INT_MAX));
  // A level-triggered shutdown signal interrupts even a long configured period.
  poll(&event, 1, timeout);
}

void pinba_collector_shutdown(void) /* {{{ */
{
  pinba_tag *tag;
  pinba_word *word;
  size_t i, thread_pool_size;
  char index[PINBA_MAX_LINE_LEN] = {0};
  pinba_report_tables *tables;
  char *report_index;

  if (!D) {
    return;
  }
  pinba_debug("shutting down..");
  pinba_request_shutdown();
  for (i = 0; i < lifecycle.collectors_started; i++) {
    pthread_join(collector_threads[i], nullptr);
  }
  free(collector_threads);
  collector_threads = nullptr;
  if (lifecycle.data_started) {
    pthread_join(data_thread, nullptr);
  }
  if (lifecycle.stats_started) {
    pthread_join(stats_thread, nullptr);
  }
  if (D->shutdown_event_fd >= 0) close(D->shutdown_event_fd);
  thread_pool_size = D->thread_pool ? D->thread_pool->size : 0;
  if (D->thread_pool) {
    th_pool_destroy(D->thread_pool);
  }
  if (D->collector_socket) {
    pinba_socket_free(D->collector_socket);
  }

  pinba_debug("shutting down with %ld (of %ld) elements in the pool",
              pinba_pool_num_records(&D->request_pool), D->request_pool.size);
  pinba_debug("shutting down with %ld (of %ld) elements in the timer pool",
              pinba_pool_num_records(&D->timer_pool), D->timer_pool.size);

  pinba_pool_destroy(&D->request_pool);
  pinba_pool_destroy(&D->timer_pool);

  for (i = 0; i < thread_pool_size; i++) {
    if (D->per_thread_request_pool[0]) pinba_pool_destroy(D->per_thread_request_pool[0] + i);
    if (D->per_thread_request_pool[1]) pinba_pool_destroy(D->per_thread_request_pool[1] + i);
    if (D->per_thread_tmp_pool) pinba_pool_destroy(D->per_thread_tmp_pool + i);
  }
  free(D->per_thread_request_pool[0]);
  free(D->per_thread_request_pool[1]);
  free(D->per_thread_tmp_pool);

  pinba_debug("shutting down with %ld elements in tag.table", pinba_lmap_count(D->tag.table));
  pinba_debug("shutting down with %ld elements in tag.name_index",
              pinba_map_count(D->tag.name_index));

  pinba_tag_reports_destroy();
  pinba_rtag_reports_destroy();
  pinba_reports_destroy();

  index[0] = '\0';
  for (tag = (pinba_tag *)pinba_map_first(D->tag.name_index, index); tag != nullptr;
       tag = (pinba_tag *)pinba_map_next(D->tag.name_index, index)) {
    delete tag;
  }

  index[0] = '\0';
  for (word = (pinba_word *)pinba_map_first(D->dictionary, index); word != nullptr;
       word = (pinba_word *)pinba_map_next(D->dictionary, index)) {
    free(word->str);
    delete word;
  }

  index[0] = '\0';
  for (tables = (pinba_report_tables *)pinba_map_first(D->reports_to_tables, index);
       tables != nullptr;
       tables = (pinba_report_tables *)pinba_map_next(D->reports_to_tables, index)) {
    pinba_map_destroy(tables->tables);
    free(tables);
  }
  pinba_map_destroy(D->reports_to_tables);

  index[0] = '\0';
  for (report_index = (char *)pinba_map_first(D->tables_to_reports, index); report_index != nullptr;
       report_index = (char *)pinba_map_next(D->tables_to_reports, index)) {
    free(report_index);
  }
  pinba_map_destroy(D->tables_to_reports);

  pinba_lmap_destroy(D->tag.table);
  pinba_map_destroy(D->tag.name_index);
  pinba_map_destroy(D->dictionary);

  while (lifecycle.locks_initialized != 0) {
    pthread_rwlock_destroy(lifecycle.locks[--lifecycle.locks_initialized]);
  }
  if (lifecycle.share_mutex_initialized) {
    pthread_mutex_destroy(&D->share_mutex);
  }
  delete D;
  D = nullptr;
  lifecycle = {};

  pinba_debug("collector shut down");
}
/* }}} */

void *pinba_collector_main(void *arg) /* {{{ */
{
  size_t thread_num = (size_t)arg;

  pinba_debug("starting up collector thread %zd", thread_num);

  try {
    pinba_eat_udp(D->collector_socket, thread_num);
  } catch (const std::exception &error) {
    pinba_error(P_ERROR, "collector initialization/receive failed: %s", error.what());
  }
  // A startup failure must not leave an ACTIVE plugin with a missing worker.
  pinba_request_shutdown();

  return nullptr;
}
/* }}} */

struct data_job_data {
  size_t start;
  size_t end;
  struct timeval now;
  unsigned int thread_num;
  size_t invalid_packets;
  size_t tmp_records;
  size_t timers_cnt;
  size_t rtags_cnt;
  size_t timers_prefix;
  unsigned int timertag_cnt;
  unsigned int res_cnt;
};

pinba_word *pinba_dictionary_word_get_or_insert_rdlock(char *str, int str_len) /* {{{ */
{
  return pinba_dictionary_intern_rdlock(&D->dictionary, &D->words_lock, str, str_len);
}
/* }}} */

static inline int request_to_record(Pinba__Request *request,
                                    pinba_stats_record_ex *record_ex) /* {{{ */
{
  pinba_word **tag_names, **tag_values;
  unsigned int tags_alloc_cnt, dict_size;
  double req_time, ru_utime, ru_stime, doc_size;
  pinba_stats_record *record = &record_ex->record;

  pinba_tmp_release_words(record_ex);

  /* save the tags */
  tag_names = record->data.tag_names;
  tag_values = record->data.tag_values;
  tags_alloc_cnt = record->data.tags_alloc_cnt;

  *record = pinba_stats_record();

  record->data.tag_names = tag_names;
  record->data.tag_values = tag_values;
  record->data.tags_alloc_cnt = tags_alloc_cnt;

  dict_size = request->n_dictionary;

  record_ex->words_cnt = 0;

  // The temporary record owns every dictionary word until transfer finishes.
  // The raw record then keeps the same dictionary alive for both request tags
  // and timer values; no timer can outlive its parent raw request.
  if (dict_size > 0) {
    unsigned int i;

    if (record_ex->words_alloc < request->n_dictionary) {
      auto **words =
          (pinba_word **)realloc(record_ex->words, sizeof(pinba_word *) * request->n_dictionary);
      if (!words) {
        pinba_warning("out of memory when allocating record_ex->words");
        return -1;
      }
      record_ex->words = words;
      record_ex->words_alloc = request->n_dictionary;
    }

    pthread_rwlock_rdlock(&D->words_lock);
    for (i = 0; i < request->n_dictionary; i++) { /* {{{ */
      char *str;
      int str_len;

      str = request->dictionary + PINBA_DICTIONARY_ENTRY_SIZE * i;
      str_len = strlen(str);

      record_ex->words[i] = nullptr;
      record_ex->words_cnt++;

      record_ex->words[i] = pinba_dictionary_intern_rdlock(
          &D->dictionary, &D->words_lock, str, str_len,
          {D->settings.ingest_dictionary_words_limit, D->settings.ingest_dictionary_bytes_limit});
      if (!record_ex->words[i]) {
        pthread_rwlock_unlock(&D->words_lock);
        return -1;
      }
    }
    /* Preflight descriptor admission before publishing any part of a Request.
       Staging words pin these names across lock upgrades and the GC pass. */
    if (D->settings.tag_gc_enabled || D->settings.tag_names_limit) {
      size_t offset = 0;
      for (size_t timer = 0; timer < request->n_timer_hit_count; ++timer) {
        const size_t count = request->timer_tag_count[timer];
        if (request->timer_hit_count[timer] && count) {
          for (size_t n = 0; n < count; ++n) {
            auto *word = record_ex->words[request->timer_tag_name[offset + n]];
            if (!pinba_tag_lookup_or_create_locked(word->str, word->len)) {
              pthread_rwlock_unlock(&D->words_lock);
              return -1;
            }
          }
        }
        offset += count;
      }
    }
    /* }}} */
    pthread_rwlock_unlock(&D->words_lock);
  }

  if (request->n_tag_name > 0) {
    unsigned int i;
    if (record->data.tags_alloc_cnt < request->n_tag_name) {
      auto **names = static_cast<pinba_word **>(
          realloc(record->data.tag_names, request->n_tag_name * sizeof(pinba_word *)));
      if (!names) {
        pinba_error(P_WARNING, "internal error: realloc(.., %d) returned nullptr",
                    request->n_tag_name * sizeof(pinba_word *));
        return -1;
      }

      record->data.tag_names = names;
      auto **values = static_cast<pinba_word **>(
          realloc(record->data.tag_values, request->n_tag_name * sizeof(pinba_word *)));
      if (!values) {
        pinba_error(P_WARNING, "internal error: realloc(.., %d) returned nullptr",
                    request->n_tag_name * sizeof(pinba_word *));
        return -1;
      }

      record->data.tag_values = values;
      memset(record->data.tag_names + record->data.tags_alloc_cnt, 0,
             sizeof(pinba_word *) * (request->n_tag_name - record->data.tags_alloc_cnt));
      memset(record->data.tag_values + record->data.tags_alloc_cnt, 0,
             sizeof(pinba_word *) * (request->n_tag_name - record->data.tags_alloc_cnt));
      record->data.tags_alloc_cnt = request->n_tag_name;
    }

    for (i = 0; i < request->n_tag_name; i++) {
      if (request->tag_name[i] >= request->n_dictionary) {
        pinba_error(P_WARNING, "malformed data: tag_name[%d] (%d) >= request->n_dictionary (%d)", i,
                    request->tag_name[i], request->n_dictionary);
        return -1;
      }

      if (request->tag_value[i] >= request->n_dictionary) {
        pinba_error(P_WARNING, "malformed data: tag_value[%d] (%d) >= request->n_dictionary (%d)",
                    i, request->tag_value[i], request->n_dictionary);
        return -1;
      }

      record->data.tag_names[i] = record_ex->words[request->tag_name[i]];
      record->data.tag_values[i] = record_ex->words[request->tag_value[i]];
      record->data.tags_cnt++;
    }
  }

  memcpy_static(record->data.script_name, request->script_name, strlen(request->script_name),
                record->data.script_name_len);
  memcpy_static(record->data.server_name, request->server_name, strlen(request->server_name),
                record->data.server_name_len);
  memcpy_static(record->data.hostname, request->hostname, strlen(request->hostname),
                record->data.hostname_len);
  if (request->schema[0]) {
    memcpy_static(record->data.schema, request->schema, strlen(request->schema),
                  record->data.schema_len);
  }
  req_time = (double)request->request_time;
  ru_utime = (double)request->ru_utime;
  ru_stime = (double)request->ru_stime;
  doc_size = (double)request->document_size / 1024;

  if (!pinba_is_valid_time_seconds(req_time) || !pinba_is_valid_time_seconds(ru_utime) ||
      !pinba_is_valid_time_seconds(ru_stime) || doc_size < 0) {
    pinba_error(P_WARNING,
                "invalid packet data: req_time=%f, ru_utime=%f, ru_stime=%f, doc_size=%f, "
                "hostname=%s, script_name=%s",
                req_time, ru_utime, ru_stime, doc_size, request->hostname, request->script_name);
  }

  req_time = pinba_sanitize_time_seconds(req_time);
  ru_utime = pinba_sanitize_time_seconds(ru_utime);
  ru_stime = pinba_sanitize_time_seconds(ru_stime);
  if (doc_size < 0) {
    doc_size = 0;
  }

  record->data.req_time = float_to_timeval(req_time);
  record->data.ru_utime = float_to_timeval(ru_utime);
  record->data.ru_stime = float_to_timeval(ru_stime);
  record->data.req_count = pinba_normalize_request_count(request->request_count);
  record->data.doc_size = (float)doc_size;                          /* Kbytes*/
  record->data.mem_peak_usage = (float)request->memory_peak / 1024; /* Kbytes */
  if (request->has_memory_footprint) {
    record->data.memory_footprint = (float)request->memory_footprint / 1024; /* Kbytes */
  } else {
    record->data.memory_footprint = 0;
  }

  record->data.status = request->has_status ? request->status : 0;
  return 0;
}
/* }}} */

inline static int _add_timers(pinba_stats_record *record, const pinba_stats_record_ex *record_ex,
                              unsigned int *timertag_cnt, int request_id,
                              unsigned int timers_cnt) /* {{{ */
{
  pinba_pool *timer_pool = &D->timer_pool;
  pinba_timer_record *timer;
  float timer_value;
  unsigned int i, j, timer_tag_cnt, timer_hit_cnt;
  int tag_value, tag_name;
  size_t tt = 0;
  pinba_word *word_ptr;
  pinba_tag *tag;
  const int dict_size = record_ex->request->n_dictionary;
  pinba_word **temp_words = record->dictionary_words;  // borrowed from the raw owner
  pinba_tag *temp_tags_static[PINBA_TEMP_DICTIONARY_SIZE] = {nullptr};
  pinba_tag **temp_tags_dynamic = nullptr;
  pinba_tag **temp_tags = temp_tags_static;
  Pinba__Request *request = record_ex->request;

  record->timers_cnt = 0;
  if (request->n_dictionary > PINBA_TEMP_DICTIONARY_SIZE) {
    temp_tags_dynamic = (pinba_tag **)calloc(request->n_dictionary, sizeof(pinba_tag *));
    // Caching is optional. An allocation failure must not leave reserved
    // timer slots uninitialized; fall back to direct registry lookups.
    temp_tags = temp_tags_dynamic;
  }
  if (temp_tags) {
    for (unsigned int n = 0; n < request->n_dictionary; n++) {
      temp_tags[n] = (pinba_tag *)pinba_map_get(D->tag.name_index, temp_words[n]->str);
    }
  }

  /* add timers to the timers hash */
  for (i = 0; i < timers_cnt; i++) {
    timer_value = request->timer_value[i];
    timer_tag_cnt = request->timer_tag_count[i];
    timer_hit_cnt = request->timer_hit_count[i];
    const size_t tag_start = tt;
    tt += timer_tag_cnt;  // Consume input tags even when this timer is skipped.
    if (!timer_hit_cnt || !timer_tag_cnt) {
      continue;
    }

    timer = record_get_timer(timer_pool, record, record->timers_cnt);
    timer->tag_num = 0;
    timer->request_id = request_id;

    if (request->n_timer_ru_stime > i) {
      timer->ru_stime = float_to_timeval(pinba_sanitize_time_seconds(request->timer_ru_stime[i]));
    } else {
      timer->ru_stime = null_timeval;
    }

    if (request->n_timer_ru_utime > i) {
      timer->ru_utime = float_to_timeval(pinba_sanitize_time_seconds(request->timer_ru_utime[i]));
    } else {
      timer->ru_utime = null_timeval;
    }

    if (!pinba_is_valid_time_seconds(timer_value)) {
      pinba_debug("timer.value is invalid: %0.3f", timer_value);
      timer_value = 0;
    }

    int allocate_num = 0;
    if (timer->tag_num_allocated < timer_tag_cnt) {
      allocate_num = timer_tag_cnt;
      if (timer_tag_cnt < PINBA_MIN_TAG_VALUES_CNT_MAGIC_NUMBER) {
        allocate_num = PINBA_MIN_TAG_VALUES_CNT_MAGIC_NUMBER;
      }
      auto *ids = static_cast<int *>(realloc(timer->tag_ids, sizeof(int) * allocate_num));
      auto **values = static_cast<pinba_word **>(
          realloc(timer->tag_values, sizeof(pinba_word *) * allocate_num));
      if (ids) timer->tag_ids = ids;
      if (values) timer->tag_values = values;
      if (ids && values) timer->tag_num_allocated = allocate_num;
    }

    if (timer_value > 0.0) {
      timer->value = float_to_timeval(timer_value);
    } else {
      timer->value = float_to_timeval(0);
    }
    timer->hit_count = timer_hit_cnt;

    record->timers_cnt++;  // Reserved slots always describe initialized timers.
    if (timer->tag_num_allocated < timer_tag_cnt) {
      pinba_count(pinba_metric::timer_tag_allocation_drops, timer_tag_cnt);
      pinba_warning("out of memory when allocating tag attributes (num: %ld)", allocate_num);
      continue;
    }

    timer->tag_num = 0;

    for (j = 0; j < timer_tag_cnt; j++) {
      tag_value = request->timer_tag_value[tag_start + j];
      tag_name = request->timer_tag_name[tag_start + j];

      timer->tag_values[timer->tag_num] = nullptr;

      if (LIKELY(tag_value < dict_size && tag_name < dict_size && tag_value >= 0 &&
                 tag_name >= 0)) {
        word_ptr = temp_words[tag_value];
        if (!word_ptr) {
          continue;
        }
      } else {
        pinba_warning("tag_value >= dict_size || tag_name >= dict_size");
        continue;
      }

      timer->tag_values[timer->tag_num] = word_ptr;

      word_ptr = temp_words[tag_name];
      tag = temp_tags ? temp_tags[tag_name]
                      : static_cast<pinba_tag *>(pinba_map_get(D->tag.name_index, word_ptr->str));

      if (!tag) {
        tag = pinba_tag_lookup_or_create_locked(word_ptr->str, word_ptr->len);
        if (!tag) {
          pinba_count(pinba_metric::timer_tag_allocation_drops);
          continue;
        }
        if (temp_tags) temp_tags[tag_name] = tag;
      }

      timer->tag_ids[timer->tag_num] = tag->id;
      timer->tag_num++;
      (*timertag_cnt)++;
    }
  }

  if (temp_tags_dynamic) {
    free(temp_tags_dynamic);
  }

  return record->timers_cnt;
}
/* }}} */

void merge_timers_func(void *job_data) /* {{{ */
{
  struct data_job_data *d = (struct data_job_data *)job_data;
  pinba_pool *timer_pool = &D->timer_pool;
  pinba_pool *tmp_pool = &D->per_thread_tmp_pool[d->thread_num];
  pinba_pool *request_pool = &D->request_pool;
  Pinba__Request *request;
  pinba_stats_record *record;
  pinba_stats_record_ex *record_ex;
  unsigned int timers_cnt, real_timers_cnt, dict_size, request_id;

  d->timers_cnt = 0;

  request_id = 0;
  pthread_rwlock_rdlock(&D->words_lock);
  for (; request_id < d->end;) {
    record_ex = REQ_POOL_EX(tmp_pool) + request_id;
    if (record_ex->request_id == SIZE_MAX) {
      request_id++;
      continue;
    }
    record = REQ_POOL(request_pool) + record_ex->request_id;
    request = record_ex->request;

    timers_cnt = request->n_timer_hit_count;
    if (timers_cnt != (unsigned int)request->n_timer_value ||
        timers_cnt != (unsigned int)request->n_timer_tag_count) {
      pinba_debug(
          "internal error: timer_hit_count_size != timer_value_size || timer_hit_count_size != "
          "timer_tag_count_size");
      request_id++;
      continue;
    }

    dict_size = request->n_dictionary;
    if (dict_size == 0 && timers_cnt > 0) {
      pinba_debug("internal error: dict_size == 0, but timers_cnt > 0");
      request_id++;
      continue;
    }

    if (timers_cnt > 0) {
      record->timers_start = d->timers_prefix + d->timers_cnt;
      if (record->timers_start >= timer_pool->size) {
        record->timers_start -= timer_pool->size;
      }

      real_timers_cnt =
          _add_timers(record, record_ex, &d->timertag_cnt, record_ex->request_id, timers_cnt);
      d->timers_cnt += real_timers_cnt;
    }
    request_id++;
  }
  pthread_rwlock_unlock(&D->words_lock);
}
/* }}} */

static void data_job_func(void *data) /* {{{ */
{
  auto *d = static_cast<data_job_data *>(data);
  pinba_pool *request_pool = D->current_read_pool + d->thread_num;
  pinba_pool *tmp_pool = D->per_thread_tmp_pool + d->thread_num;
  const auto process = [&](auto &&self, Pinba__Request *request) -> void {
    if (!request) return;
    const auto stage = [&] {
      const pinba_metric_duration duration{pinba_metric::prepare_ns};
      pinba_count(pinba_metric::requests_checked);
      const auto error = pinba_validate_request(*request);
      if (error != pinba_request_error::none) {
        constexpr pinba_metric reasons[] = {
            pinba_metric::requests_valid, pinba_metric::bad_timer_arrays,
            pinba_metric::bad_flattened_tags, pinba_metric::bad_dictionary_index,
            pinba_metric::bad_representation};
        pinba_count(pinba_metric::requests_invalid);
        pinba_count(reasons[static_cast<size_t>(error)]);
        d->invalid_packets++;
        return;
      }
      pinba_count(pinba_metric::requests_valid);
      if (tmp_pool->in == tmp_pool->size && pinba_pool_grow(tmp_pool, 0) != P_SUCCESS) {
        pinba_count(pinba_metric::stage_rejects);
        return;
      }
      auto *record_ex = REQ_POOL_EX(tmp_pool) + tmp_pool->in;
      d->tmp_records = tmp_pool->in + 1;
      record_ex->request = request;  // The detached read pool owns the tree.
      record_ex->can_free = 0;
      if (request_to_record(request, record_ex) < 0) {
        pinba_tmp_release_words(record_ex);
        pinba_count(pinba_metric::resource_rejects);
      } else {
        timeval_to_pinba_timeval(d->now, record_ex->record.time);
        tmp_pool->in++;
        pinba_count(pinba_metric::requests_staged);
      }
    };
    stage();
    for (size_t child = 0; child < request->n_requests; child++)
      self(self, request->requests[child]);
  };
  for (size_t i = 0; i < request_pool->in; i++) process(process, REQ_DATA_POOL(request_pool)[i]);
}
/* }}} */

static void request_copy_job_func(void *job_data) /* {{{ */
{
  unsigned int i, tmp_id;
  pinba_stats_record_ex *temp_record_ex;
  pinba_stats_record *temp_record, *record;
  struct data_job_data *d = (struct data_job_data *)job_data;
  pinba_pool *tmp_pool = D->per_thread_tmp_pool + d->thread_num;
  pinba_pool *request_pool = &D->request_pool;

  tmp_id = request_pool->in + d->start;
  if (tmp_id >= request_pool->size) {
    tmp_id -= request_pool->size;
  }

  for (i = 0; i < d->end; i++) {
    pinba_word **tag_names, **tag_values;
    unsigned int tags_alloc_cnt, n;

    temp_record_ex = REQ_POOL_EX(tmp_pool) + i;
    temp_record_ex->request_id = SIZE_MAX;
    temp_record = &temp_record_ex->record;
    record = REQ_POOL(request_pool) + tmp_id;

    /* save the tags */
    tag_names = record->data.tag_names;
    tag_values = record->data.tag_values;
    tags_alloc_cnt = record->data.tags_alloc_cnt;
    pinba_record_release_words(record);
    pinba_word **dictionary_words = record->dictionary_words;
    const unsigned int dictionary_words_alloc = record->dictionary_words_alloc;

    memcpy(record, temp_record, sizeof(pinba_stats_record));
    record->active = 1;

    record->counter = D->request_pool_counter + d->start + i;
    record->data.tag_names = tag_names;
    record->data.tag_values = tag_values;
    record->data.tags_alloc_cnt = tags_alloc_cnt;
    record->dictionary_words = dictionary_words;
    record->dictionary_words_alloc = dictionary_words_alloc;
    record->dictionary_words_count = 0;

    if (pinba_test_init_failure("raw_copy_buffer") &&
        strstr(temp_record->data.script_name, "_copyfail")) {
      record->active = 0;
      record->data.tags_cnt = 0;
      continue;
    }
    if (record->dictionary_words_alloc < temp_record_ex->words_cnt) {
      auto **words = (pinba_word **)realloc(record->dictionary_words,
                                            temp_record_ex->words_cnt * sizeof(pinba_word *));
      if (!words) {
        record->active = 0;
        record->data.tags_cnt = 0;
        continue;
      }
      record->dictionary_words = words;
      record->dictionary_words_alloc = temp_record_ex->words_cnt;
    }

    if (record->data.tags_alloc_cnt < temp_record->data.tags_cnt) {
      auto **names = static_cast<pinba_word **>(
          realloc(record->data.tag_names, temp_record->data.tags_cnt * sizeof(pinba_word *)));
      if (!names) {
        pinba_error(P_WARNING, "internal error: realloc(.., %d) returned nullptr",
                    temp_record->data.tags_cnt * sizeof(pinba_word *));
        record->active = 0;
        record->data.tags_cnt = 0;
        continue;
      }

      record->data.tag_names = names;
      auto **values = static_cast<pinba_word **>(
          realloc(record->data.tag_values, temp_record->data.tags_cnt * sizeof(pinba_word *)));
      if (!values) {
        pinba_error(P_WARNING, "internal error: realloc(.., %d) returned nullptr",
                    temp_record->data.tags_cnt * sizeof(pinba_word *));
        record->active = 0;
        record->data.tags_cnt = 0;
        continue;
      }

      record->data.tag_values = values;
      memset(record->data.tag_names + record->data.tags_alloc_cnt, 0,
             sizeof(char *) * (temp_record->data.tags_cnt - record->data.tags_alloc_cnt));
      memset(record->data.tag_values + record->data.tags_alloc_cnt, 0,
             sizeof(char *) * (temp_record->data.tags_cnt - record->data.tags_alloc_cnt));
      record->data.tags_alloc_cnt = temp_record->data.tags_cnt;
    }

    // Move the staging references instead of retain/release pairs on shared
    // word cache lines. Timer merging borrows them from the raw record.
    for (n = 0; n < temp_record_ex->words_cnt; n++) {
      record->dictionary_words[n] = temp_record_ex->words[n];
      temp_record_ex->words[n] = nullptr;
    }
    record->dictionary_words_count = temp_record_ex->words_cnt;
    record->data.tags_cnt = 0;
    for (n = 0; n < temp_record->data.tags_cnt; n++) {
      record->data.tag_names[n] = temp_record->data.tag_names[n];
      record->data.tag_values[n] = temp_record->data.tag_values[n];
      record->data.tags_cnt++;
    }
    temp_record->data.tags_cnt = 0;

    d->rtags_cnt += record->data.tags_cnt;

    d->timers_cnt += pinba_stored_timer_count(*temp_record_ex->request);
    d->res_cnt++;
    temp_record_ex->request_id = tmp_id;
    pinba_count(pinba_metric::timers_skipped,
                temp_record_ex->request->n_timer_hit_count -
                    pinba_stored_timer_count(*temp_record_ex->request));

    if (tmp_id == (request_pool->size - 1)) {
      tmp_id = 0;
    } else {
      tmp_id++;
    }
  }
}
/* }}} */

bool pinba_prepare_report_jobs(reports_job_data **base, unsigned int *base_size,
                               reports_job_data **rtag, unsigned int *rtag_size,
                               reports_job_data **tag, unsigned int *tag_size) {
  struct job_buffer {
    pthread_rwlock_t *lock;
    pinba_array_t *reports;
    reports_job_data **buffer;
    unsigned int *size;
    const char *name;
  };
  job_buffer buffers[] = {
      {&D->base_reports_lock, &D->base_reports_arr, base, base_size, "base report jobs"},
      {&D->rtag_reports_lock, &D->rtag_reports_arr, rtag, rtag_size, "request-tag report jobs"},
      {&D->tag_reports_lock, &D->tag_reports_arr, tag, tag_size, "timer-tag report jobs"}};
  for (auto &buffer : buffers) {
    pthread_rwlock_rdlock(buffer.lock);
    const int result = pinba_ensure_reports_job_capacity(buffer.buffer, buffer.size,
                                                         buffer.reports->size, buffer.name);
    pthread_rwlock_unlock(buffer.lock);
    if (result != P_SUCCESS) return false;
  }
  return true;
}

void *pinba_data_main(void *) /* {{{ */
{
  struct timeval launch, tv1;
  struct data_job_data *job_data_arr = nullptr;
  pinba_pool *request_pool = &D->request_pool;
  thread_pool_barrier_t *barrier1 = nullptr, *barrier2 = nullptr, *barrier3 = nullptr;
  thread_pool_barrier_t *barrier4 = nullptr, *barrier5 = nullptr, *barrier6 = nullptr,
                        *barrier7 = nullptr;
  struct reports_job_data *rep_job_data_arr = nullptr;
  struct reports_job_data *tag_rep_job_data_arr = nullptr;
  struct reports_job_data *rtag_rep_job_data_arr = nullptr;
  unsigned int base_reports_alloc = 0, rtag_reports_alloc = 0, tag_reports_alloc = 0;
  int barriers_initialized = 0;

  if (pinba_test_init_failure("data_buffers")) goto cleanup;
  barrier1 = (thread_pool_barrier_t *)pinba_malloc_or_log(sizeof(*barrier1), "data barrier1");
  barrier2 = (thread_pool_barrier_t *)pinba_malloc_or_log(sizeof(*barrier2), "data barrier2");
  barrier3 = (thread_pool_barrier_t *)pinba_malloc_or_log(sizeof(*barrier3), "data barrier3");
  barrier4 = (thread_pool_barrier_t *)pinba_malloc_or_log(sizeof(*barrier4), "data barrier4");
  barrier5 = (thread_pool_barrier_t *)pinba_malloc_or_log(sizeof(*barrier5), "data barrier5");
  barrier6 = (thread_pool_barrier_t *)pinba_malloc_or_log(sizeof(*barrier6), "data barrier6");
  barrier7 = (thread_pool_barrier_t *)pinba_malloc_or_log(sizeof(*barrier7), "data barrier7");
  if (UNLIKELY(!barrier1 || !barrier2 || !barrier3 || !barrier4 || !barrier5 || !barrier6 ||
               !barrier7)) {
    goto cleanup;
  }

  th_pool_barrier_init(barrier1);
  th_pool_barrier_init(barrier2);
  th_pool_barrier_init(barrier3);
  th_pool_barrier_init(barrier4);
  th_pool_barrier_init(barrier5);
  th_pool_barrier_init(barrier6);
  th_pool_barrier_init(barrier7);
  barriers_initialized = 1;

  pinba_debug("starting up data harvester thread");

  job_data_arr = (struct data_job_data *)pinba_malloc_or_log(
      sizeof(struct data_job_data) * D->thread_pool->size, "data worker job buffer");
  if (UNLIKELY(!job_data_arr)) {
    goto cleanup;
  }
  memset(job_data_arr, 0, sizeof(struct data_job_data) * D->thread_pool->size);

  D->workers_ready.fetch_add(1);
  gettimeofday(&launch, nullptr);
  for (;;) {
    size_t records_to_copy, timers_added, free_slots, records_created;
    size_t accounted, lost_tmp_records = 0, rtags_found;
    uint64_t batch_started = 0;
    size_t i;
    pinba_pool *pool_tmp;

    if (D->in_shutdown) {
      break;
    }

    /* since we now support multi-request packets, we cannot assume that
       the number of data packets == the number of requests, so we have to do this
       in two steps */

    /* Step 1: harvest the data and put the decoded packets to per-thread temp pools */

    /* swap the pools and free the lock */
    pthread_rwlock_wrlock(&D->per_thread_pools_lock);
    pool_tmp = D->current_write_pool;
    D->current_write_pool = D->current_read_pool;
    D->current_read_pool = pool_tmp;
    pthread_rwlock_unlock(&D->per_thread_pools_lock);
    pinba_log_udp_metrics_periodically();
    pinba_log_report_metrics_periodically();

    records_to_copy = 0;
    for (i = 0; i < D->thread_pool->size; i++) {
      pinba_pool *temp_request_pool = D->current_read_pool + i;
      records_to_copy += temp_request_pool->in;
    }

    if (!records_to_copy) {
      goto sleep;
    }

    batch_started = pinba_now_ns();
    memset(job_data_arr, 0, sizeof(struct data_job_data) * D->thread_pool->size);

    th_pool_barrier_start(barrier1);
    for (i = 0; i < D->thread_pool->size; i++) {
      pinba_pool *request_pool = D->current_read_pool + i;
      if (request_pool->in == 0) {
        continue;
      }
      job_data_arr[i].thread_num = i;
      job_data_arr[i].now = launch;
      th_pool_dispatch(D->thread_pool, barrier1, data_job_func, &(job_data_arr[i]));
    }
    th_pool_barrier_wait(barrier1);

    records_to_copy = 0;
    for (i = 0; i < D->thread_pool->size; i++) {
      pinba_pool *tmp_pool = D->per_thread_tmp_pool + i;
      records_to_copy += tmp_pool->in;
    }

    if (!records_to_copy) {
      goto sleep;
    }

    pthread_rwlock_wrlock(&D->collector_lock);

    if (pinba_test_init_failure("report_job_buffers") ||
        !pinba_prepare_report_jobs(&rep_job_data_arr, &base_reports_alloc, &rtag_rep_job_data_arr,
                                   &rtag_reports_alloc, &tag_rep_job_data_arr,
                                   &tag_reports_alloc)) {
      pinba_count(pinba_metric::raw_allocation_drops, records_to_copy);
      pthread_rwlock_unlock(&D->collector_lock);
      goto sleep;
    }

    /* determine how much free slots we have in the request pool */
    free_slots = request_pool->size - pinba_pool_num_records(request_pool) - 1;
    if (free_slots < records_to_copy) {
      lost_tmp_records = records_to_copy - free_slots;
      pinba_error(P_WARNING,
                  "%d free slots found in the request pool, throwing away %d new requests! "
                  "increase your request pool size accordingly",
                  free_slots, lost_tmp_records);
      records_to_copy = free_slots;
    }

    /* process new stats data and update base reports */
    accounted = 0;
    th_pool_barrier_start(barrier2);
    for (i = 0; i < D->thread_pool->size; i++) {
      pinba_pool *tmp_pool = D->per_thread_tmp_pool + i;

      if (tmp_pool->in == 0) {
        continue;
      }

      job_data_arr[i].start = accounted;
      job_data_arr[i].thread_num = i;
      job_data_arr[i].res_cnt = 0;
      job_data_arr[i].timers_cnt = 0;
      job_data_arr[i].end = tmp_pool->in;
      if (tmp_pool->in > records_to_copy) {
        job_data_arr[i].end = records_to_copy;
      }
      accounted += job_data_arr[i].end;
      records_to_copy -= job_data_arr[i].end;
      th_pool_dispatch(D->thread_pool, barrier2, request_copy_job_func, &(job_data_arr[i]));
    }
    th_pool_barrier_wait(barrier2);

    records_created = 0;
    timers_added = 0;
    rtags_found = 0;
    for (i = 0; i < D->thread_pool->size; i++) {
      struct data_job_data *data = &job_data_arr[i];
      pinba_pool *tmp_pool = D->per_thread_tmp_pool + i;

      records_created += data->res_cnt;
      timers_added += data->timers_cnt;
      rtags_found += data->rtags_cnt;
      tmp_pool->in = 0;
    }

    if (records_created < accounted) {
      pinba_count(pinba_metric::raw_allocation_drops, accounted - records_created);
      size_t position = request_pool->in;
      size_t counter = 0;
      for (i = 0; i < D->thread_pool->size; i++) {
        auto *temporary = REQ_POOL_EX(D->per_thread_tmp_pool + i);
        for (size_t n = 0; n < job_data_arr[i].end; n++) {
          if (temporary[n].request_id == SIZE_MAX) continue;
          auto &source = REQ_POOL(request_pool)[temporary[n].request_id];
          auto &target = REQ_POOL(request_pool)[position];
          if (temporary[n].request_id != position) std::swap(source, target);
          temporary[n].request_id = position;
          target.counter = D->request_pool_counter + counter++;
          position = (position + 1) % request_pool->size;
        }
      }
    }
    D->request_pool_counter += records_created;

    /* update base reports - one report per thread */
    pthread_rwlock_rdlock(&D->base_reports_lock);

    for (i = 0; i < D->base_reports_arr.size; i++) {
      pinba_std_report *report = (pinba_std_report *)D->base_reports_arr.data[i];

      pthread_rwlock_wrlock(&report->lock);
      if (report->start.tv_sec == 0) {
        pinba_stats_record *record = REQ_POOL(request_pool) + request_pool->in;
        report->start = record->time;
        report->request_pool_start_id = record->counter;
      }
      pthread_rwlock_unlock(&report->lock);
    }

    if (base_reports_alloc > 0) {
      memset(rep_job_data_arr, 0, sizeof(struct reports_job_data) * base_reports_alloc);
    }

    th_pool_barrier_start(barrier4);
    for (i = 0; i < D->base_reports_arr.size; i++) {
      rep_job_data_arr[i].prefix = request_pool->in;
      rep_job_data_arr[i].count = records_created;
      rep_job_data_arr[i].report = D->base_reports_arr.data[i];
      rep_job_data_arr[i].add = 1;
      th_pool_dispatch(D->thread_pool, barrier4, update_reports_func, &(rep_job_data_arr[i]));
    }
    th_pool_barrier_wait(barrier4);
    pthread_rwlock_unlock(&D->base_reports_lock);

    if (rtags_found) {
      /* update rtag reports - one report per thread */
      pthread_rwlock_rdlock(&D->rtag_reports_lock);

      for (i = 0; i < D->rtag_reports_arr.size; i++) {
        pinba_std_report *report = (pinba_std_report *)D->rtag_reports_arr.data[i];

        pthread_rwlock_wrlock(&report->lock);
        if (report->start.tv_sec == 0) {
          pinba_stats_record *record = REQ_POOL(request_pool) + request_pool->in;
          report->start = record->time;
          report->request_pool_start_id = record->counter;
        }
        pthread_rwlock_unlock(&report->lock);
      }

      if (rtag_reports_alloc > 0) {
        memset(rtag_rep_job_data_arr, 0, sizeof(struct reports_job_data) * rtag_reports_alloc);
      }

      th_pool_barrier_start(barrier7);
      for (i = 0; i < D->rtag_reports_arr.size; i++) {
        rtag_rep_job_data_arr[i].prefix = request_pool->in;
        rtag_rep_job_data_arr[i].count = records_created;
        rtag_rep_job_data_arr[i].report = D->rtag_reports_arr.data[i];
        rtag_rep_job_data_arr[i].add = 1;
        th_pool_dispatch(D->thread_pool, barrier7, update_reports_func,
                         &(rtag_rep_job_data_arr[i]));
      }
      th_pool_barrier_wait(barrier7);
      pthread_rwlock_unlock(&D->rtag_reports_lock);
    }

    if (timers_added > 0) {
      unsigned int timer_pool_in;

      /* create timers and update timer reports */
      pthread_rwlock_wrlock(&D->timer_lock);

      const int reserved = timer_pool_add(timers_added);
      if (reserved < 0) {
        pinba_count(pinba_metric::timer_allocation_drops, timers_added);
        pthread_rwlock_unlock(&D->timer_lock);
        goto publish_requests;
      }
      timer_pool_in = reserved;

      th_pool_barrier_start(barrier3);

      timers_added = 0;
      for (i = 0; i < D->thread_pool->size; i++) {
        if (job_data_arr[i].end == 0) {
          continue;
        }
        job_data_arr[i].timers_prefix = timers_added + timer_pool_in;
        timers_added += job_data_arr[i].timers_cnt;
      }

      for (i = 0; i < D->thread_pool->size; i++) {
        if (job_data_arr[i].end == 0) {
          continue;
        }

        job_data_arr[i].thread_num = i;
        // Keep the accepted staging-record count from request_copy_job_func.
        // Datagram counts differ after validation failures or nested Requests;
        // using them can access stale staging slots and their dictionary words.
        th_pool_dispatch(D->thread_pool, barrier3, merge_timers_func, &(job_data_arr[i]));
      }
      th_pool_barrier_wait(barrier3);
      pinba_count(pinba_metric::timers_admitted, timers_added);
      pthread_rwlock_unlock(&D->timer_lock);

      pthread_rwlock_rdlock(&D->timer_lock);
      pthread_rwlock_rdlock(&D->tag_reports_lock);

      for (i = 0; i < D->tag_reports_arr.size; i++) {
        pinba_std_report *report = (pinba_std_report *)D->tag_reports_arr.data[i];

        pthread_rwlock_wrlock(&report->lock);
        if (report->start.tv_sec == 0) {
          pinba_stats_record *record = REQ_POOL(request_pool) + request_pool->in;
          report->start = record->time;
          report->request_pool_start_id = record->counter;
        }
        pthread_rwlock_unlock(&report->lock);
      }

      for (i = 0; i < D->thread_pool->size; i++) {
        D->timertags_cnt += job_data_arr[i].timertag_cnt;
      }

      if (tag_reports_alloc > 0) {
        memset(tag_rep_job_data_arr, 0, sizeof(struct reports_job_data) * tag_reports_alloc);
      }

      th_pool_barrier_start(barrier5);
      for (i = 0; i < D->tag_reports_arr.size; i++) {
        tag_rep_job_data_arr[i].prefix = request_pool->in;
        tag_rep_job_data_arr[i].count = records_created;
        tag_rep_job_data_arr[i].report = D->tag_reports_arr.data[i];
        tag_rep_job_data_arr[i].add = 1;

        th_pool_dispatch(D->thread_pool, barrier5, update_reports_func, &(tag_rep_job_data_arr[i]));
      }
      th_pool_barrier_wait(barrier5);

      pthread_rwlock_unlock(&D->tag_reports_lock);
      pthread_rwlock_unlock(&D->timer_lock);
    }

  publish_requests:
    pinba_count(pinba_metric::raw_admitted, records_created);
    if ((request_pool->in + records_created) >= request_pool->size) {
      request_pool->in = (request_pool->in + records_created) - request_pool->size;
    } else {
      request_pool->in += records_created;
    }
    pthread_rwlock_unlock(&D->collector_lock);

    if (lost_tmp_records > 0) {
      pthread_rwlock_wrlock(&D->stats_lock);
      D->stats.lost_tmp_records += lost_tmp_records;
      pinba_count(pinba_metric::raw_capacity_drops, lost_tmp_records);
      pthread_rwlock_unlock(&D->stats_lock);
    }

  sleep:
    for (i = 0; i < D->thread_pool->size; i++) {
      pinba_pool *tmp_pool = D->per_thread_tmp_pool + i;
      for (size_t n = 0; n < job_data_arr[i].tmp_records; n++) {
        pinba_tmp_release_words(REQ_POOL_EX(tmp_pool) + n);
        REQ_POOL_EX(tmp_pool)[n].request = nullptr;
      }
      if (job_data_arr[i].invalid_packets != 0) {
        pthread_rwlock_wrlock(&D->stats_lock);
        D->stats.invalid_request_data += job_data_arr[i].invalid_packets;
        pthread_rwlock_unlock(&D->stats_lock);
      }
      job_data_arr[i].invalid_packets = 0;
      job_data_arr[i].tmp_records = 0;
      tmp_pool->in = 0;
      for (size_t n = 0; n < D->current_read_pool[i].in; n++) {
        pinba__request__free_unpacked(REQ_DATA_POOL(D->current_read_pool + i)[n], nullptr);
        REQ_DATA_POOL(D->current_read_pool + i)[n] = nullptr;
      }
      if (D->current_read_pool[i].in != 0) {
        pinba_count(pinba_metric::udp_completed, D->current_read_pool[i].in);
        pinba_counter(pinba_metric::queue_live).fetch_sub(D->current_read_pool[i].in);
      }
      D->current_read_pool[i].in = 0;
      D->current_read_pool[i].out = 0;
    }

    if (batch_started != 0) {
      pinba_count(pinba_metric::pipeline_batches);
      pinba_count(pinba_metric::pipeline_ns, pinba_now_ns() - batch_started);
    }
    launch.tv_sec += D->settings.stats_gathering_period / 1000000;
    launch.tv_usec += D->settings.stats_gathering_period % 1000000;

    if (launch.tv_usec > 1000000) {
      launch.tv_usec -= 1000000;
      launch.tv_sec++;
    }

    gettimeofday(&tv1, nullptr);
    timersub(&launch, &tv1, &tv1);

    if (LIKELY(tv1.tv_sec >= 0 && tv1.tv_usec >= 0)) {
      pinba_wait_for_shutdown(static_cast<int64_t>(tv1.tv_sec) * 1000000 + tv1.tv_usec);
    } else { /* we were locked too long: run right now, but re-schedule next launch */
      gettimeofday(&launch, nullptr);
      tv1.tv_sec = D->settings.stats_gathering_period / 1000000;
      tv1.tv_usec = D->settings.stats_gathering_period % 1000000;
      timeradd(&launch, &tv1, &launch);
    }
  }
cleanup:
  pinba_request_shutdown();
  free(rep_job_data_arr);
  free(tag_rep_job_data_arr);
  free(rtag_rep_job_data_arr);
  free(job_data_arr);

  if (barriers_initialized) {
    th_pool_barrier_destroy(barrier1);
    th_pool_barrier_destroy(barrier2);
    th_pool_barrier_destroy(barrier3);
    th_pool_barrier_destroy(barrier4);
    th_pool_barrier_destroy(barrier5);
    th_pool_barrier_destroy(barrier6);
    th_pool_barrier_destroy(barrier7);
  }
  free(barrier1);
  free(barrier2);
  free(barrier3);
  free(barrier4);
  free(barrier5);
  free(barrier6);
  free(barrier7);

  return nullptr;
}
/* }}} */

time_t last_error_time;
char last_file_line[PINBA_ERR_BUFFER];
char last_errormsg[PINBA_ERR_BUFFER];

pthread_mutex_t error_mutex = PTHREAD_MUTEX_INITIALIZER;

char *pinba_error_ex(int return_error, int type, const char *file, int line, const char *format,
                     ...) /* {{{ */
{
  va_list args{};
  const char *type_name;
  char *tmp;
  char message_body[PINBA_ERR_BUFFER];
  char errormsg[PINBA_ERR_BUFFER];

  if (D && (D->settings.log_level & type) == 0) {
    return nullptr;
  }

  // Map legacy log types to modern log levels
  pinba::LogLevel modern_level = pinba::LogLevel::INFO;
  switch (type) {
    case P_DEBUG_DUMP:
    case P_DEBUG:
      type_name = "debug";
      modern_level = pinba::LogLevel::DEBUG;
      break;
    case P_NOTICE:
      type_name = "notice";
      modern_level = pinba::LogLevel::NOTICE;
      break;
    case P_WARNING:
      type_name = "warning";
      modern_level = pinba::LogLevel::WARNING;
      break;
    case P_ERROR:
      type_name = "error";
      modern_level = pinba::LogLevel::ERROR;
      // Update error metrics
      if (D) {
        pinba::MetricsRegistry::instance().counter("errors_total").increment();
      }
      break;
    default:
      type_name = "unknown error";
      modern_level = pinba::LogLevel::WARNING;
      break;
  }

  va_start(args, format);
  // NOLINTBEGIN(clang-analyzer-valist.Uninitialized)
  vsnprintf(message_body, sizeof(message_body), format, args);
  // NOLINTEND(clang-analyzer-valist.Uninitialized)
  va_end(args);
  int prefix_len =
      snprintf(errormsg, sizeof(errormsg), "[PINBA] %s: %s:%d ", type_name, file, line);
  if (prefix_len < 0) {
    errormsg[0] = '\0';
  } else if ((size_t)prefix_len < sizeof(errormsg)) {
    const size_t message_max_len = sizeof(errormsg) - (size_t)prefix_len - 1;
    snprintf(errormsg + prefix_len, sizeof(errormsg) - (size_t)prefix_len, "%.*s",
             (int)message_max_len, message_body);
  }

  if (!return_error) {
    // Use modern async logger if available, fallback to legacy
    if (D) {
      // Check for duplicate suppression (legacy behavior)
      time_t t = time(nullptr);
      char file_line[PINBA_ERR_BUFFER] = "\0";
      snprintf(file_line, sizeof(file_line), "%s:%d", file, line);

      pthread_mutex_lock(&error_mutex);
      if ((t - last_error_time) < 1 && strcmp(last_file_line, file_line) == 0) {
        /* don't flood the logs */
        pthread_mutex_unlock(&error_mutex);
        return nullptr;
      }
      last_error_time = t;
      snprintf(last_file_line, sizeof(last_file_line), "%s:%d", file, line);
      snprintf(last_errormsg, sizeof(last_errormsg), "%s", errormsg);
      pthread_mutex_unlock(&error_mutex);

      // Use modern logger
      pinba::Logger::instance().log(modern_level, file, line, nullptr, errormsg);
    } else {
      // Fallback to legacy synchronous logging
      time_t t;
      struct tm tm_buf;
      struct tm *tmp;
      char timebuf[256] = {0};
      char file_line[PINBA_ERR_BUFFER] = "\0";

      pthread_mutex_lock(&error_mutex);
      t = time(nullptr);
      snprintf(file_line, sizeof(file_line), "%s:%d", file, line);

      if ((t - last_error_time) < 1 && strcmp(last_file_line, file_line) == 0) {
        pthread_mutex_unlock(&error_mutex);
        return nullptr;
      }
      last_error_time = t;
      snprintf(last_file_line, sizeof(last_file_line), "%s:%d", file, line);
      snprintf(last_errormsg, sizeof(last_errormsg), "%s", errormsg);

      tmp = localtime_r(&t, &tm_buf);

      if (tmp) {
        strftime(timebuf, sizeof(timebuf), "%Y-%m-%d %H:%M:%S", tmp);
        fprintf(stderr, "[%s] %s\n", timebuf, errormsg);
      } else {
        fprintf(stderr, "%s\n", errormsg);
      }
      fflush(stderr);
      pthread_mutex_unlock(&error_mutex);
    }
    return nullptr;
  }
  tmp = strdup(errormsg);
  return tmp;
}
/* }}} */

struct pinba_epoll_owner {
  int fd;
  ~pinba_epoll_owner() {
    if (fd >= 0) close(fd);
  }
};
#define PINBA_VLEN 64

#if PINBA_ENGINE_HAVE_RECVMMSG

#ifdef MSG_WAITFORONE
#define PINBA_RECVMMSG_FLAGS MSG_WAITFORONE
#else
#define PINBA_RECVMMSG_FLAGS 0
#endif

void pinba_eat_udp(pinba_socket *sock, size_t thread_num) /* {{{ */
{
  if (!sock) {
    return;
  }

  const auto msgs_owner = std::unique_ptr<mmsghdr, decltype(&free)>(
      static_cast<mmsghdr *>(calloc(PINBA_VLEN, sizeof(mmsghdr))), free);
  const auto iovecs_owner = std::unique_ptr<iovec, decltype(&free)>(
      static_cast<iovec *>(calloc(PINBA_VLEN, sizeof(iovec))), free);
  const auto bufs_owner = std::unique_ptr<char, decltype(&free)>(
      static_cast<char *>(calloc(PINBA_VLEN, PINBA_UDP_BUFFER_SIZE)), free);
  auto *msgs = msgs_owner.get();
  auto *iovecs = iovecs_owner.get();
  auto *bufs = bufs_owner.get();

  if (!msgs || !iovecs || !bufs) {
    pinba_error(P_ERROR, "out of memory in pinba_eat_udp");
    return;
  }

  pinba_control_buffer controls[PINBA_VLEN];
  for (int i = 0; i < PINBA_VLEN; i++) {
    msgs[i].msg_hdr.msg_control = controls[i].bytes;
    iovecs[i].iov_base = bufs + PINBA_UDP_BUFFER_SIZE * i;
    iovecs[i].iov_len = PINBA_UDP_BUFFER_SIZE;
    msgs[i].msg_hdr.msg_iov = &iovecs[i];
    msgs[i].msg_hdr.msg_iovlen = 1;
  }

  const int epoll_fd = epoll_create1(EPOLL_CLOEXEC);
  const pinba_epoll_owner epoll_owner{epoll_fd};
  if (epoll_fd == -1) {
    pinba_error(P_ERROR, "epoll_create1() failed: %s (%d)", strerror(errno), errno);
    return;
  }

  struct epoll_event ev = {};
  ev.events = EPOLLIN | EPOLLET;
  ev.data.fd = sock->listen_sock;

  if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, sock->listen_sock, &ev) == -1) {
    pinba_error(P_ERROR, "epoll_ctl() failed: %s (%d)", strerror(errno), errno);
    return;
  }

  ev.events = EPOLLIN;  // Level-triggered, never consumed: wake every collector.
  ev.data.fd = D->shutdown_event_fd;
  if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, D->shutdown_event_fd, &ev) < 0) return;

  std::vector<epoll_event> events(PINBA_VLEN);
  const int recv_flags = PINBA_RECVMMSG_FLAGS | MSG_DONTWAIT;
  D->workers_ready.fetch_add(1);

  while (!D->in_shutdown.load()) {
    int ready = epoll_wait(epoll_fd, events.data(), static_cast<int>(events.size()), -1);
    if (ready == -1) {
      if (errno == EINTR) {
        continue;
      }
      pinba_error(P_WARNING, "epoll_wait() failed: %s (%d)", strerror(errno), errno);
      continue;
    }

    for (int e = 0; e < ready; ++e) {
      if (events[e].data.fd == D->shutdown_event_fd) return;
      if (!(events[e].events & (EPOLLIN | EPOLLERR | EPOLLHUP))) {
        continue;
      }

      while (!D->in_shutdown.load()) {
        for (auto &message : std::span(msgs, PINBA_VLEN)) {
          message.msg_hdr.msg_controllen = CMSG_SPACE(sizeof(uint32_t));
          message.msg_hdr.msg_flags = 0;
        }
        const int num = recvmmsg(sock->listen_sock, msgs, PINBA_VLEN, recv_flags, nullptr);

        if (num > 0) {
          pinba_pool *req_pool;

          pthread_rwlock_rdlock(&D->per_thread_pools_lock);
          req_pool = D->current_write_pool + thread_num;

          // Collectors share the metric cache lines: accumulate per batch and
          // publish once instead of several atomic RMWs per datagram.
          uint64_t bytes = 0, decode_ns = 0, decode_errors = 0, drops = 0, enqueued = 0;
          for (int i = 0; i < num; i++) {
            bytes += msgs[i].msg_len;
            const auto decode_started = pinba_now_ns();
            auto *request = pinba__request__unpack(
                nullptr, msgs[i].msg_len,
                reinterpret_cast<const unsigned char *>(bufs + PINBA_UDP_BUFFER_SIZE * i));

            decode_ns += pinba_now_ns() - decode_started;
            if (UNLIKELY(request == nullptr)) {
              decode_errors++;
              continue;
            }

            if (pinba_pool_push(req_pool, 0, request) != P_SUCCESS) {
              pinba__request__free_unpacked(request, nullptr);
              drops++;
              continue;
            }
            enqueued++;
          }

          // The kernel drop counter is cumulative; the newest datagram suffices.
          pinba_udp_kernel_sample(msgs[num - 1].msg_hdr);
          pinba_udp_record_receive(num);
          pinba_count(pinba_metric::udp_bytes, bytes);
          pinba_count(pinba_metric::udp_decode_ns, decode_ns);
          if (decode_errors) pinba_count(pinba_metric::udp_decode_errors, decode_errors);
          if (drops) pinba_udp_record_drop(drops);
          if (enqueued) {
            // Publish before releasing the pool lock: the data thread swaps
            // pools under the write lock and subtracts only after that.
            pinba_count(pinba_metric::udp_enqueued, enqueued);
            const auto queued =
                pinba_counter(pinba_metric::queue_live).fetch_add(enqueued) + enqueued;
            pinba_peak(pinba_metric::queue_peak, queued);
          }

          pthread_rwlock_unlock(&D->per_thread_pools_lock);
          pinba_log_udp_metrics_periodically();
        } else if (num == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
          break;
        } else if (num == -1 && errno == EINTR) {
          continue;
        } else if (num == -1) {
          pinba_error(P_WARNING, "recvmmsg() failed: %s (%d)", strerror(errno), errno);
          break;
        } else {
          pinba_error(P_WARNING, "recvmmsg() returned 0");
          break;
        }
      }
    }
  }
}
/* }}} */
#else
void pinba_eat_udp(pinba_socket *sock, size_t thread_num) /* {{{ */
{
  if (!sock) {
    return;
  }

  const int epoll_fd = epoll_create1(EPOLL_CLOEXEC);
  const pinba_epoll_owner epoll_owner{epoll_fd};
  if (epoll_fd == -1) {
    pinba_error(P_ERROR, "epoll_create1() failed: %s (%d)", strerror(errno), errno);
    return;
  }

  struct epoll_event ev = {};
  ev.events = EPOLLIN | EPOLLET;
  ev.data.fd = sock->listen_sock;

  if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, sock->listen_sock, &ev) == -1) {
    pinba_error(P_ERROR, "epoll_ctl() failed: %s (%d)", strerror(errno), errno);
    return;
  }

  ev.events = EPOLLIN;  // Level-triggered, never consumed: wake every collector.
  ev.data.fd = D->shutdown_event_fd;
  if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, D->shutdown_event_fd, &ev) < 0) return;

  std::vector<epoll_event> events(PINBA_VLEN);
  D->workers_ready.fetch_add(1);

  while (!D->in_shutdown.load()) {
    int ready = epoll_wait(epoll_fd, events.data(), static_cast<int>(events.size()), -1);
    if (ready == -1) {
      if (errno == EINTR) {
        continue;
      }
      pinba_error(P_WARNING, "epoll_wait() failed: %s (%d)", strerror(errno), errno);
      continue;
    }

    for (int e = 0; e < ready; ++e) {
      if (events[e].data.fd == D->shutdown_event_fd) return;
      if (!(events[e].events & (EPOLLIN | EPOLLERR | EPOLLHUP))) {
        continue;
      }

      while (!D->in_shutdown.load()) {
        unsigned char buf[PINBA_UDP_BUFFER_SIZE];
        pinba_control_buffer control;
        iovec data{buf, sizeof(buf)};
        msghdr message{};
        message.msg_iov = &data;
        message.msg_iovlen = 1;
        message.msg_control = control.bytes;
        message.msg_controllen = sizeof(control.bytes);
        const int ret = recvmsg(sock->listen_sock, &message, MSG_DONTWAIT);

        if (ret >= 0) {
          pinba_udp_record_receive(1);
          pinba_count(pinba_metric::udp_bytes, ret);
          pinba_udp_kernel_sample(message);
          Pinba__Request *request;
          pinba_pool *req_pool;

          pthread_rwlock_rdlock(&D->per_thread_pools_lock);
          req_pool = D->current_write_pool + thread_num;

          const auto decode_started = pinba_now_ns();
          request = pinba__request__unpack(nullptr, ret, buf);
          pinba_count(pinba_metric::udp_decode_ns, pinba_now_ns() - decode_started);
          if (LIKELY(request != nullptr)) {
            if (pinba_pool_push(req_pool, 0, request) != P_SUCCESS) {
              pinba__request__free_unpacked(request, nullptr);
              pinba_udp_record_drop(1);
            } else {
              pinba_count(pinba_metric::udp_enqueued);
              const auto queued = pinba_counter(pinba_metric::queue_live).fetch_add(1) + 1;
              pinba_peak(pinba_metric::queue_peak, queued);
            }
          } else {
            pinba_udp_record_decode_error();
          }

          pthread_rwlock_unlock(&D->per_thread_pools_lock);
          pinba_log_udp_metrics_periodically();
          continue;
        }

        if (ret == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
          break;
        }

        if (ret == -1 && errno == EINTR) {
          continue;
        }

        if (ret == -1) {
          pinba_error(P_WARNING, "recv() failed: %s (%d)", strerror(errno), errno);
        } else {
          pinba_error(P_WARNING, "recv() returned 0");
        }
        break;
      }
    }
  }
}
/* }}} */
#endif

void pinba_socket_free(pinba_socket *socket) /* {{{ */
{
  if (!socket) {
    return;
  }

  if (socket->listen_sock >= 0) {
    close(socket->listen_sock);
    socket->listen_sock = -1;
  }

  free(socket);
}
/* }}} */

static bool pinba_set_socket_nonblocking(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags == -1) {
    return false;
  }
  if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1) {
    return false;
  }
  return true;
}

pinba_socket *pinba_socket_open(char *ip, int listen_port) /* {{{ */
{
  struct sockaddr_in addr;
  pinba_socket *s;
  int sfd, yes = 1;

  if ((sfd = socket(AF_INET, SOCK_DGRAM, 0)) == -1) {
    pinba_error(P_ERROR, "socket() failed: %s (%d)", strerror(errno), errno);
    return nullptr;
  }

  if (setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(int)) == -1) {
    close(sfd);
    return nullptr;
  }

  s = (pinba_socket *)calloc(1, sizeof(pinba_socket));
  if (!s) {
    close(sfd);
    return nullptr;
  }
  s->listen_sock = sfd;
#ifdef SO_RXQ_OVFL
  const int tracking = 1;
  if (setsockopt(sfd, SOL_SOCKET, SO_RXQ_OVFL, &tracking, sizeof(tracking)) == 0) {
    pinba_counter(pinba_metric::kernel_tracking).store(1);
  }
#endif

  memset(&addr, 0, sizeof(addr));

  addr.sin_family = AF_INET;
  addr.sin_port = htons(listen_port);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);

  if (ip && *ip) {
    struct in_addr tmp;

    if (inet_aton(ip, &tmp)) {
      addr.sin_addr.s_addr = tmp.s_addr;
    } else {
      pinba_error(P_WARNING, "inet_aton(%s) failed, listening on ANY IP-address", ip);
    }
  }

  if (bind(s->listen_sock, (struct sockaddr *)&addr, sizeof(addr))) {
    pinba_socket_free(s);
    pinba_error(P_ERROR, "bind() failed: %s (%d)", strerror(errno), errno);
    return nullptr;
  }

  if (!pinba_set_socket_nonblocking(s->listen_sock)) {
    pinba_error(P_WARNING, "failed to set UDP socket to non-blocking mode: %s (%d)",
                strerror(errno), errno);
  }

  return s;
}
/* }}} */

#ifndef PINBA_ENGINE_HAVE_STRNDUP
char *pinba_strndup(const char *s, unsigned int length) /* {{{ */
{
  char *p;

  p = (char *)malloc(length + 1);
  if (UNLIKELY(p == nullptr)) {
    return p;
  }
  if (length) {
    memcpy(p, s, length);
  }
  p[length] = 0;
  return p;
}
/* }}} */
#endif

/*
 * vim600: sw=4 ts=4 fdm=marker
 */
