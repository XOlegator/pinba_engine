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

/* MariaDB's server headers require my_global.h (and MYSQL_SERVER) to be seen
   first. MySQL 8.x removed my_global.h, so __has_include keeps this inert there. */
#if defined(__has_include)
#if __has_include(<my_global.h>)
#define MYSQL_SERVER 1
#include <my_global.h>
#endif
#endif

#include <sql/table.h>

#include "pinba.h"
#include "pinba_dictionary.h"
#include "pinba_runtime.h"

#if defined(PINBA_ENGINE_DEBUG_ON) && !defined(DBUG_ON)
#undef DBUG_OFF
#define DBUG_ON
#endif

#if defined(PINBA_ENGINE_DEBUG_OFF) && !defined(DBUG_OFF)
#define DBUG_OFF
#undef DBUG_ON
#endif

#define MYSQL_SERVER 1
#include <mysql/mysql_version.h>
#include <sql/field.h>
#include <sql/handler.h>
#if __has_include(<violite.h>)
#include <violite.h>
#endif

#include <my_dir.h>
#include <mysql.h>
#include <mysql/plugin.h>
#if defined(__has_include) && __has_include(<mysql/service_mysql_alloc.h>)
#include <mysql/service_mysql_alloc.h>
#else
#include <my_sys.h> /* MariaDB: my_malloc/my_free live here, not in a service header */
#endif

#include <cstdint>
#include <unordered_map>

#include "ha_pinba.h"
#include "pinba_lmap.h"
#include "pinba_map.h"

/* MySQL 8.x <-> MariaDB server-API shims; must follow the server headers above. */
#include "pinba_maria_compat.h"

/* Global variables */
static unsigned long long ingest_dictionary_words_limit_var = 0;
static unsigned long long ingest_dictionary_bytes_limit_var = 0;
static unsigned long long tag_names_limit_var = 0;
#ifdef MARIADB_BASE_VERSION
static my_bool tag_gc_enabled_var = false;
#else
static bool tag_gc_enabled_var = false;
#endif
static int port_var = 0;
static char *address_var = nullptr;
static int data_pool_size_var = 0;
static int temp_pool_size_var = 0;
static int timer_pool_size_var = 0;
static int temp_pool_size_limit_var = 0;
static int request_pool_size_var = 0;
static int stats_history_var = 0;
static int stats_gathering_period_var = 0;
static int cpu_start_var = 0;
static int histogram_max_time_var = 0;
static int histogram_size_var = 0;
static int data_job_size_var = 0;
static unsigned int log_level_var = P_ERROR | P_WARNING | P_NOTICE;

/* global daemon struct, created once per process and used everywhere */
pinba_daemon *D;

static std::unordered_map<std::string, PINBA_SHARE *> pinba_open_tables;

static inline void *pinba_table_type_to_ptr(unsigned char table_type) {
  return reinterpret_cast<void *>(static_cast<uintptr_t>(table_type) + 1U);
}

static inline unsigned char pinba_ptr_to_table_type(const void *value) {
  return static_cast<unsigned char>(reinterpret_cast<uintptr_t>(value) - 1U);
}

/* prototypes */
#ifdef MARIADB_BASE_VERSION
static handler *pinba_create_handler(handlerton *hton, TABLE_SHARE *table, MEM_ROOT *mem_root);
#else
static handler *pinba_create_handler(handlerton *hton, TABLE_SHARE *table, bool partitioned,
                                     MEM_ROOT *mem_root);
#endif
static void pinba_share_destroy(PINBA_SHARE *share);

#if defined(HAVE_PSI_INTERFACE)
void init_pinba_psi_keys() {}
#endif

const char *type_names[] = /* {{{ */
    {"unknown",
     "status",
     "active_reports",
     "request",
     "timer",
     "timertag",
     "tag",
     "histogram",
     "info",
     "grouped by script_name",
     "grouped by server_name",
     "grouped by hostname",
     "grouped by server_name and script_name",
     "grouped by hostname and script_name",
     "grouped by hostname and server_name",
     "grouped by hostname, server_name and script_name",
     "grouped by status",
     "grouped by script_name and status",
     "grouped by server_name and status",
     "grouped by hostname and status",
     "grouped by hostname, script_name and status",
     "grouped by schema",
     "grouped by schema and script_name",
     "grouped by schema and server_name",
     "grouped by schema and hostname",
     "grouped by schema, hostname and script_name",
     "grouped by schema, hostname and status",
     "grouped by 1 tag",
     "grouped by 2 tags",
     "grouped by N tags",
     "grouped by script_name and 1 tag",
     "grouped by script_name and 2 tags",
     "grouped by script_name and N tags",
     "grouped by script_name, host_name, server_name and 1 tag",
     "grouped by script_name, host_name, server_name and 2 tags",
     "grouped by script_name, host_name, server_name and N tags",
     "grouped by 1 request tag",
     "grouped by 2 request tags",
     "grouped by N request tags",
     "grouped by hostname and 1 tag",
     "grouped by hostname and 2 tags",
     "grouped by hostname and N tags"};
/* }}} */

/* <utilities> {{{ */

static inline unsigned char pinba_get_table_type(const char *str, size_t len,
                                                 char *report_kind) /* {{{ */
{
  const char *colon;
  int histogram = 0, table_type = PINBA_TABLE_UNKNOWN;

  *report_kind = PINBA_BASE_REPORT_KIND;

  if (!str || !len) {
    return PINBA_TABLE_UNKNOWN;
  }

  colon = strchr(str, ':');
  if (colon) {
    /* ignore params */
    len = colon - str;
  }

  if (len > 3 && memcmp(str, "hv.", 3) == 0) {
    histogram = 1;
    str = str + 3;
    len = len - 3;
  }

  switch (len) {
    case 12: /* sizeof("tag2_report2") */
      if (!memcmp(str, "rtag2_report", len)) {
        *report_kind = PINBA_RTAG_REPORT_KIND;
        table_type = PINBA_TABLE_RTAG2_REPORT;
      }
      if (!memcmp(str, "rtagN_report", len)) {
        *report_kind = PINBA_RTAG_REPORT_KIND;
        table_type = PINBA_TABLE_RTAGN_REPORT;
      }
      if (!memcmp(str, "tag2_report2", len)) {
        *report_kind = PINBA_TAG_REPORT_KIND;
        table_type = PINBA_TABLE_TAG2_REPORT2;
      }
      if (!memcmp(str, "tagN_report2", len)) {
        *report_kind = PINBA_TAG_REPORT_KIND;
        table_type = PINBA_TABLE_TAGN_REPORT2;
      }
      break;
    case 11: /* sizeof("tag2_report") */
      if (!memcmp(str, "rtag_report", len)) {
        *report_kind = PINBA_RTAG_REPORT_KIND;
        table_type = PINBA_TABLE_RTAG_REPORT;
      }
      if (!memcmp(str, "tag2_report", len)) {
        *report_kind = PINBA_TAG_REPORT_KIND;
        table_type = PINBA_TABLE_TAG2_REPORT;
      }
      if (!memcmp(str, "tag_report2", len)) {
        *report_kind = PINBA_TAG_REPORT_KIND;
        table_type = PINBA_TABLE_TAG_REPORT2;
      }
      if (!memcmp(str, "tagN_report", len)) {
        *report_kind = PINBA_TAG_REPORT_KIND;
        table_type = PINBA_TABLE_TAGN_REPORT;
      }
      break;
    case 10: /* sizeof("tag_report") - 1 */
      if (!memcmp(str, "rtag2_info", len)) {
        *report_kind = PINBA_RTAG_REPORT_KIND;
        table_type = PINBA_TABLE_RTAG2_INFO;
      }
      if (!memcmp(str, "rtagN_info", len)) {
        *report_kind = PINBA_RTAG_REPORT_KIND;
        table_type = PINBA_TABLE_RTAGN_INFO;
      }
      if (!memcmp(str, "tag_report", len)) {
        *report_kind = PINBA_TAG_REPORT_KIND;
        table_type = PINBA_TABLE_TAG_REPORT;
      }
      break;
    case 9: /* sizeof("tag2_info") - 1 */
      if (!memcmp(str, "rtag_info", len)) {
        *report_kind = PINBA_RTAG_REPORT_KIND;
        table_type = PINBA_TABLE_RTAG_INFO;
      }
      if (!memcmp(str, "tag2_info", len)) {
        *report_kind = PINBA_TAG_REPORT_KIND;
        table_type = PINBA_TABLE_TAG2_INFO;
      }
      if (!memcmp(str, "tagN_info", len)) {
        *report_kind = PINBA_TAG_REPORT_KIND;
        table_type = PINBA_TABLE_TAGN_INFO;
      }
      break;
    case 8: /* sizeof("timertag") - 1 */
      if (!memcmp(str, "timertag", len)) {
        *report_kind = PINBA_TAG_REPORT_KIND;
        table_type = PINBA_TABLE_TIMERTAG;
      }
      if (!memcmp(str, "tag_info", len)) {
        *report_kind = PINBA_TAG_REPORT_KIND;
        table_type = PINBA_TABLE_TAG_INFO;
      }
      if (!memcmp(str, "report10", len)) {
        table_type = PINBA_TABLE_REPORT10;
      }
      if (!memcmp(str, "report11", len)) {
        table_type = PINBA_TABLE_REPORT11;
      }
      if (!memcmp(str, "report12", len)) {
        table_type = PINBA_TABLE_REPORT12;
      }
      if (!memcmp(str, "report13", len)) {
        table_type = PINBA_TABLE_REPORT13;
      }
      if (!memcmp(str, "report14", len)) {
        table_type = PINBA_TABLE_REPORT14;
      }
      if (!memcmp(str, "report15", len)) {
        table_type = PINBA_TABLE_REPORT15;
      }
      if (!memcmp(str, "report16", len)) {
        table_type = PINBA_TABLE_REPORT16;
      }
      if (!memcmp(str, "report17", len)) {
        table_type = PINBA_TABLE_REPORT17;
      }
      if (!memcmp(str, "report18", len)) {
        table_type = PINBA_TABLE_REPORT18;
      }
      break;
    case 7: /* sizeof("request") - 1 */
      if (!memcmp(str, "request", len)) {
        table_type = PINBA_TABLE_REQUEST;
      }
      if (!memcmp(str, "report1", len)) {
        table_type = PINBA_TABLE_REPORT1;
      }
      if (!memcmp(str, "report2", len)) {
        table_type = PINBA_TABLE_REPORT2;
      }
      if (!memcmp(str, "report3", len)) {
        table_type = PINBA_TABLE_REPORT3;
      }
      if (!memcmp(str, "report4", len)) {
        table_type = PINBA_TABLE_REPORT4;
      }
      if (!memcmp(str, "report5", len)) {
        table_type = PINBA_TABLE_REPORT5;
      }
      if (!memcmp(str, "report6", len)) {
        table_type = PINBA_TABLE_REPORT6;
      }
      if (!memcmp(str, "report7", len)) {
        table_type = PINBA_TABLE_REPORT7;
      }
      if (!memcmp(str, "report8", len)) {
        table_type = PINBA_TABLE_REPORT8;
      }
      if (!memcmp(str, "report9", len)) {
        table_type = PINBA_TABLE_REPORT9;
      }
      break;
    case 14: /* sizeof("active_reports") - 1 */
      if (!memcmp(str, "active_reports", len)) {
        table_type = PINBA_TABLE_ACTIVE_REPORTS;
      }
      break;
    case 6:
      if (!memcmp(str, "status", len)) {
        table_type = PINBA_TABLE_STATUS;
      }
      break;
    case 5: /* sizeof("timer") - 1 */
      if (!memcmp(str, "timer", len)) {
        table_type = PINBA_TABLE_TIMER;
      }
      break;
    case 4: /* sizeof("info") - 1 */
      if (!memcmp(str, "info", len)) {
        table_type = PINBA_TABLE_REPORT_INFO;
      }
      break;
    case 3: /* sizeof("tag") - 1 */
      if (!memcmp(str, "tag", len)) {
        table_type = PINBA_TABLE_TAG;
      }
  }

  if (histogram) {
    return PINBA_TABLE_HISTOGRAM_VIEW;
  }
  return table_type;
}
/* }}} */

static inline int pinba_parse_params(TABLE *table, unsigned char type, PINBA_SHARE *share) /* {{{ */
{
  char *str_copy, *comma, *p, *equal, *end;
  char *colon[3];
  size_t len;
  int num = 0, c_num = 0;
  int parse_only = 0;
  unsigned char tmp_hv_type;
  char report_kind = PINBA_BASE_REPORT_KIND;

  if (type == PINBA_TABLE_HISTOGRAM_VIEW) {
    len = table->s->comment.length - 3;
    str_copy = strdup(table->s->comment.str + 3);

    tmp_hv_type = pinba_get_table_type(str_copy, len, &report_kind);
    if (tmp_hv_type == PINBA_TABLE_UNKNOWN) {
      free(str_copy);
      return -1;
    }

    if (share) {
      share->hv_table_type = tmp_hv_type;
    }
  } else {
    len = table->s->comment.length;
    str_copy = strdup(table->s->comment.str);
    pinba_get_table_type(str_copy, len, &report_kind);
  }

  if (!share) {
    parse_only = 1;
  } else {
    share->report_kind = report_kind;
  }

  colon[0] = strchr(str_copy, ':');
  if (!colon[0]) {
    /* no params */
    free(str_copy);
    return 0;
  }

  colon[0]++; /* skip the colon */
  if (colon[0][0] == '\0') {
    /* colon was the last character */
    free(str_copy);
    return -1;
  }

  colon[1] = strchr(colon[0], ':');
  if (colon[1]) {
    *colon[1] = '\0';
  }

  /* parameters are strings separated by commas: "<report_name>:param1,param2" */

  comma = strchr(colon[0], ',');
  if (!comma) {
    if (strlen(colon[0]) > 0) {
      if (!parse_only) {
        share->params = (char **)realloc(share->params, (num + 1) * sizeof(char *));
        share->params[num] = strdup(colon[0]);
      }
      num++;
    }
  } else {
    p = colon[0];
    if (colon[1]) {
      end = colon[1];
    } else {
      end = str_copy + len;
    }
    do {
      if ((comma - p) > 0) {
        if (!parse_only) {
          share->params = (char **)realloc(share->params, (num + 1) * sizeof(char *));
          share->params[num] = strndup(p, comma - p);
        }
        p = comma + 1;
        num++;
      } else {
        num = -1;
        goto out;
      }
    } while (p < end && (comma = strchr(p, ',')) != nullptr);

    if (!parse_only && p < end) {
      share->params = (char **)realloc(share->params, (num + 1) * sizeof(char *));
      share->params[num] = strdup(p);
      num++;
    }
  }

  if (!parse_only) {
    share->params_num = num;
  }

  if (!colon[1]) {
    free(str_copy);
    return num;
  }

  colon[2] = strchr(colon[1] + 1, ':');
  if (colon[2]) {
    *colon[2] = '\0';
  }

  /* conditions are values separated by commas: "<report_name>:<params>:cond1=value1,cond2=value2"
   */

  if (colon[1]) {
    p = colon[1] + 1;
    if (colon[2]) {
      end = colon[2];
    } else {
      end = str_copy + len;
    }

    /* there are some conditions in the comment */
    comma = strchr(p, ',');
    if (p < end) {
      do {
        equal = strchr(p, '=');
        if (!equal || equal >= (comma ? comma : end)) {
          num = -1;
          goto out;
        }
        if (std::string_view(p, equal - p) == "histogram_max_time") {
          int maximum;
          if (!pinba_parse_histogram_max(
                  std::string_view(equal + 1, (comma ? comma : end) - equal - 1), maximum)) {
            num = -1;
            goto out;
          }
        }
        if (!parse_only) {
          share->cond_names = (char **)realloc(share->cond_names, (c_num + 1) * sizeof(char *));
          share->cond_names[c_num] = strndup(p, equal - p);
          share->cond_values = (char **)realloc(share->cond_values, (c_num + 1) * sizeof(char *));
          share->cond_values[c_num] = strndup(equal + 1, (comma ? comma : end) - equal - 1);
          c_num++;
        }
        p = comma ? comma + 1 : end;
        comma = strchr(p, ',');
      } while (p < end);
    }
  }

  if (!parse_only) {
    share->cond_num = c_num;
  }

  /* Legacy integer prefixes stay unchanged; p= explicitly selects exact decimal ranks. */

  if (colon[2]) {
    p = colon[2] + 1;
    end = str_copy + len;
    const bool fractional = strncmp(p, "p=", 2) == 0;
    if (fractional) {
      p += 2;
      if (p == end) {
        num = -1;
        goto out;
      }
    }

    if (p < end) {
      comma = strchr(p, ',');
      do {
        if (comma) {
          *comma = '\0';
        }

        pinba_percentile percentile{};
        if (fractional) {
          if (!pinba_parse_fractional_percentile(p, percentile) || (comma && comma + 1 == end)) {
            num = -1;
            goto out;
          }
        } else {
          const long value =
              strtol(p, nullptr, 10);  // Preserve legacy prefix parsing, including 99.9 -> 99.
          if (value <= 0 || value > 100) {
            num = -1;
            goto out;
          }
          percentile.value = value;
        }

        if (!parse_only) {
          auto *values = static_cast<pinba_percentile *>(
              realloc(share->percentiles, (share->percentiles_num + 1) * sizeof(pinba_percentile)));
          if (!values) {
            num = -1;
            goto out;
          }
          share->percentiles = values;
          share->percentiles[share->percentiles_num] = percentile;
          share->percentiles_num++;
        }
        p = comma ? comma + 1 : end;
        comma = strchr(p, ',');
      } while (p < end);
    }
  }

out:

  free(str_copy);
  return num;
}
/* }}} */

#define PINBA_TAG_PARAM_PREFIX "tag."
#define PINBA_TAG_PARAM_PREFIX_LEN strlen(PINBA_TAG_PARAM_PREFIX)

static inline int pinba_parse_conditions(PINBA_SHARE *share, pinba_std_report *report) /* {{{ */
{
  unsigned int i;

  report->histogram_data = pinba_lmap_create();
  report->histogram_max_time = histogram_max_time_var;
  report->histogram_segment = (float)histogram_max_time_var / (float)histogram_size_var;
  report->start.tv_sec = 0;
  report->start.tv_usec = 0;

  if (!share->cond_num) {
    return 0;
  }

  pthread_rwlock_rdlock(&D->words_lock);
  for (i = 0; i < share->cond_num; i++) {
    if (strcmp(share->cond_names[i], "min_time") == 0) {
      report->flags |= PINBA_REPORT_CONDITIONAL;
      report->cond.min_time = strtod(share->cond_values[i], nullptr);
    } else if (strcmp(share->cond_names[i], "max_time") == 0) {
      report->flags |= PINBA_REPORT_CONDITIONAL;
      report->cond.max_time = strtod(share->cond_values[i], nullptr);
    } else if (strcmp(share->cond_names[i], "histogram_max_time") == 0) {
      pinba_parse_histogram_max(share->cond_values[i], report->histogram_max_time);
      report->histogram_segment =
          (float)report->histogram_max_time / (float)D->settings.histogram_size;
    } else if (strlen(share->cond_names[i]) > PINBA_TAG_PARAM_PREFIX_LEN &&
               memcmp(share->cond_names[i], PINBA_TAG_PARAM_PREFIX, PINBA_TAG_PARAM_PREFIX_LEN) ==
                   0) {
      /* found a tag */
      report->flags |= PINBA_REPORT_TAGGED;
      report->cond.tags_cnt++;
      report->cond.tag_names =
          (pinba_word **)realloc(report->cond.tag_names, report->cond.tags_cnt * sizeof(void *));
      report->cond.tag_names[report->cond.tags_cnt - 1] =
          pinba_dictionary_word_get_or_insert_rdlock(
              share->cond_names[i] + PINBA_TAG_PARAM_PREFIX_LEN,
              strlen(share->cond_names[i] + PINBA_TAG_PARAM_PREFIX_LEN));
      report->cond.tag_values =
          (pinba_word **)realloc(report->cond.tag_values, report->cond.tags_cnt * sizeof(void *));
      report->cond.tag_values[report->cond.tags_cnt - 1] =
          pinba_dictionary_word_get_or_insert_rdlock(share->cond_values[i],
                                                     strlen(share->cond_values[i]));
    }
  }
  pthread_rwlock_unlock(&D->words_lock);
  return 0;
}
/* }}} */

static inline float pinba_round(float num, int prec_index) /* {{{ */
{
  double fraction, integral;
  long fraction_int;

  fraction = modf(num, &integral);
  fraction_int = (long)(fraction * prec_index);

  num = (float)(integral + (double)fraction_int / prec_index);
  return num;
}
/* }}} */

[[maybe_unused]] static unsigned char *pinba_get_key(PINBA_SHARE *share, size_t *length,
                                                     bool) /* {{{ */
{
  *length = share->table_name_length;
  return (unsigned char *)share->table_name;
}
/* }}} */

static int pinba_engine_init(void *p) /* {{{ */
{
  pinba_daemon_settings settings;
  handlerton *pinba_hton = (handlerton *)p;

  DBUG_ENTER("pinba_engine_init");

#if defined(HAVE_PSI_INTERFACE)
  init_pinba_psi_keys();
#endif

  settings.ingest_dictionary_words_limit = ingest_dictionary_words_limit_var;
  settings.ingest_dictionary_bytes_limit = ingest_dictionary_bytes_limit_var;
  settings.tag_names_limit = tag_names_limit_var;
  settings.tag_gc_enabled = tag_gc_enabled_var;
  settings.stats_history = stats_history_var;
  settings.stats_gathering_period = stats_gathering_period_var;
  settings.request_pool_size = request_pool_size_var;
  settings.data_pool_size = data_pool_size_var ? data_pool_size_var : temp_pool_size_var;
  settings.temp_pool_size = temp_pool_size_var;
  settings.timer_pool_size = timer_pool_size_var < PINBA_TIMER_POOL_GROW_SIZE
                                 ? PINBA_TIMER_POOL_GROW_SIZE
                                 : timer_pool_size_var;
  settings.data_job_size = data_job_size_var;
  settings.histogram_size = histogram_size_var;
  settings.log_level = log_level_var;

  /* default value of temp_pool_size_limit is temp_pool_size * 10 */
  if (!temp_pool_size_limit_var || temp_pool_size_limit_var < temp_pool_size_var) {
    settings.temp_pool_size_limit = temp_pool_size_var * 10;
  } else {
    settings.temp_pool_size_limit = temp_pool_size_limit_var;
  }
  settings.port = port_var;
  settings.address = address_var;
  settings.cpu_start = cpu_start_var;

  try {
    if (pinba_collector_init(settings) != P_SUCCESS) {
      DBUG_RETURN(1);
    }
  } catch (const std::exception &error) {
    pinba_error(P_ERROR, "collector initialization failed: %s", error.what());
    pinba_collector_shutdown();
    DBUG_RETURN(1);
  }

  pinba_open_tables.clear();

#ifndef MARIADB_BASE_VERSION
  pinba_hton->state = SHOW_OPTION_YES; /* MariaDB's handlerton has no `state` field */
#endif
  pinba_hton->create = pinba_create_handler;

  DBUG_RETURN(0);
}
/* }}} */

static int pinba_engine_shutdown(void *) /* {{{ */
{
  DBUG_ENTER("pinba_engine_shutdown");

  pinba_collector_shutdown();

  pinba_open_tables.clear();

  DBUG_RETURN(0);
}
/* }}} */

[[maybe_unused]] static int pinba_engine_check_uninstall(void *p) /* {{{ */
{
  (void)p;
  return 0;
}
/* }}} */

static void netstr_to_key(const unsigned char *key, pinba_index_st *index) /* {{{ */
{
  index->str.len = key[0];
  if (index->str.val) {
    free(index->str.val);
  }
  if (index->str.len > 0) {
    index->str.val = strdup((const char *)key + 2);
    index->str.val[index->str.len] = '\0';
  } else {
    index->str.val = nullptr;
  }
}
/* }}} */

static inline int pinba_tags_to_string(pinba_word **tag_names, pinba_word **tag_values,
                                       int tags_cnt, char **str, int *str_len) /* {{{ */
{
  int i;
  int total_len;

  if (!tags_cnt) {
    return 0;
  }

  *str_len = 0;
  for (i = 0; i < tags_cnt; i++) {
    *str_len += tag_names[i]->len + strlen("=") + tag_values[i]->len + strlen(",");
  }

  total_len = *str_len;
  (*str) = (char *)malloc((size_t)total_len + 1);
  if (!*str) {
    *str_len = 0;
    return 0;
  }
  *str_len = 0;
  for (i = 0; i < tags_cnt; i++) {
    *str_len += snprintf(*str + *str_len, (size_t)(total_len + 1 - *str_len), "%s=%s,",
                         tag_names[i]->str, tag_values[i]->str);
  }

  *str_len -= 1; /* cut off the last comma */

  (*str)[*str_len] = '\0';
  return 1;
}
/* }}} */

static inline float pinba_histogram_value(pinba_std_report *report, void *data,
                                          size_t percent_value) /* {{{ */
{
  size_t i, num;
  float rem;
  size_t value;

  if (!percent_value) {
    percent_value = 1;
  }

  num = 0;
  for (i = 0; i < D->settings.histogram_size; i++) {
    value = (size_t)pinba_lmap_get(data, i);
    num += value;

    if (num >= percent_value) {
      rem = 1 - (((float)num - (float)percent_value) / (float)value);
      return report->histogram_segment * ((float)i + rem);
    }
  }
  /* check for empty report here */
  if (!num) {
    return 0;
  }
  return report->histogram_segment * D->settings.histogram_size;
}
/* }}} */

static inline void pinba_table_to_report_dtor(const char *table_name) /* {{{ */
{
  // Constructors hold their report registry before share_mutex. Follow the
  // same order while detaching a table, including when other reports are being
  // created concurrently. Destruction below uses the already-held registries.
  struct registry_guard {
    registry_guard() {
      pthread_rwlock_wrlock(&D->base_reports_lock);
      pthread_rwlock_wrlock(&D->rtag_reports_lock);
      pthread_rwlock_wrlock(&D->tag_reports_lock);
    }
    ~registry_guard() {
      pthread_rwlock_unlock(&D->tag_reports_lock);
      pthread_rwlock_unlock(&D->rtag_reports_lock);
      pthread_rwlock_unlock(&D->base_reports_lock);
    }
  } registries;
  pinba_report_tables *tables;
  pinba_std_report *std;
  char *index;

  pthread_mutex_lock(&D->share_mutex);

  index = (char *)pinba_map_get(D->tables_to_reports, table_name);
  if (!index) {
    pthread_mutex_unlock(&D->share_mutex);
    return;
  }

  // The table owns this index copy. Detach it even for an inactive report;
  // leaving it in the map causes reuse/double-free after DROP and shutdown.
  pinba_map_delete(D->tables_to_reports, table_name);

  tables = (pinba_report_tables *)pinba_map_get(D->reports_to_tables, index);
  if (!tables) {
    /* we're not aware of a report until you do a SELECT from it, so it's ok */
    free(index);
    pthread_mutex_unlock(&D->share_mutex);
    return;
  }

  pinba_map_delete(tables->tables, table_name);

  if (!tables->std) {
    if (pinba_map_count(tables->tables) == 0) {
      pinba_map_delete(D->reports_to_tables, index);
      pinba_map_destroy(tables->tables);
      free(tables);
    }
    free(index);
    pthread_mutex_unlock(&D->share_mutex);
    /* this is also kind of ok, since we actually create reports only when there is any data */
    return;
  }

  std = tables->std;

  pthread_rwlock_wrlock(&std->lock);
  if (--std->use_cnt == 0) {
    /* destroy the report */
    pthread_rwlock_unlock(&std->lock);

    pinba_map_delete(D->reports_to_tables, index);
    pinba_map_destroy(tables->tables);
    free(tables);

    switch (std->report_kind) {
      case PINBA_BASE_REPORT_KIND: {
        pinba_report *report = (pinba_report *)std;
        pinba_map_delete(D->base_reports, std->index);
        pinba_array_delete(&D->base_reports_arr, report);
        pinba_report_dtor(report, 0);
      } break;
      case PINBA_TAG_REPORT_KIND: {
        pinba_tag_report *report = (pinba_tag_report *)std;
        pinba_map_delete(D->tag_reports, std->index);
        pinba_array_delete(&D->tag_reports_arr, report);
        pinba_tag_report_dtor(report, 0);
      } break;
      case PINBA_RTAG_REPORT_KIND: {
        pinba_rtag_report *report = (pinba_rtag_report *)std;
        pinba_map_delete(D->rtag_reports, std->index);
        pinba_array_delete(&D->rtag_reports_arr, report);
        pinba_rtag_report_dtor(report, 0);
      } break;
    }
  } else {
    /* unlock and go ahead */
    pthread_rwlock_unlock(&std->lock);
  }
  free(index);
  pthread_mutex_unlock(&D->share_mutex);
  return;
}
/* }}} */

int pinba_update_report_tables(pinba_std_report *std, char *index) /* {{{ */
{
  pinba_report_tables *report_tables;

  pthread_mutex_lock(&D->share_mutex);
  report_tables = (pinba_report_tables *)pinba_map_get(D->reports_to_tables, index);
  if (!report_tables) {
    pinba_error(
        P_ERROR,
        "report_tables struct for report %s is missing, this is an internal error, please report",
        index);
    pthread_mutex_unlock(&D->share_mutex);
    return 0;
  }

  if (!report_tables->std) {
    std->use_cnt = pinba_map_count(report_tables->tables);
    report_tables->std = (pinba_std_report *)std;
  }

  pthread_mutex_unlock(&D->share_mutex);
  return 1;
}
/* }}} */

/* </utilities> }}} */

/* <reports> {{{ */

static inline void pinba_get_tag_report_id(PINBA_SHARE *share) /* {{{ */
{
  int len;
  unsigned int i;
  unsigned char type;

  type = share->table_type;
  if (share->table_type == PINBA_TABLE_HISTOGRAM_VIEW) {
    type = share->hv_table_type;
  }

  len = snprintf((char *)share->index, sizeof(share->index), "%d", type);
  if (len < 0 || (size_t)len >= sizeof(share->index)) {
    len = sizeof(share->index) - 1;
  }
  for (i = 0; i < share->params_num && (size_t)len < sizeof(share->index) - 1; i++) {
    int n =
        snprintf((char *)share->index + len, sizeof(share->index) - len, "|%s", share->params[i]);
    if (n < 0) {
      break;
    }
    len += n;
    if ((size_t)len >= sizeof(share->index)) {
      len = sizeof(share->index) - 1;
      break;
    }
  }

  if (share->cond_num) {
    for (i = 0; i < share->cond_num && (size_t)len < sizeof(share->index) - 1; i++) {
      int n = snprintf((char *)share->index + len, sizeof(share->index) - len, "|%s=%s",
                       share->cond_names[i], share->cond_values[i]);
      if (n < 0) {
        break;
      }
      len += n;
      if ((size_t)len >= sizeof(share->index)) {
        len = sizeof(share->index) - 1;
        break;
      }
    }
  }
}
/* }}} */

static inline void pinba_get_report_id(PINBA_SHARE *share) /* {{{ */
{
  int len;
  unsigned int i;
  unsigned char type;

  type = share->table_type;
  if (share->table_type == PINBA_TABLE_HISTOGRAM_VIEW) {
    type = share->hv_table_type;
  }

  len = snprintf((char *)share->index, sizeof(share->index), "%d", type);
  if (len < 0 || (size_t)len >= sizeof(share->index)) {
    len = sizeof(share->index) - 1;
  }

  if (share->cond_num) {
    for (i = 0; i < share->cond_num && (size_t)len < sizeof(share->index) - 1; i++) {
      int n = snprintf((char *)share->index + len, sizeof(share->index) - len, "|%s=%s",
                       share->cond_names[i], share->cond_values[i]);
      if (n < 0) {
        break;
      }
      len += n;
      if ((size_t)len >= sizeof(share->index)) {
        len = sizeof(share->index) - 1;
        break;
      }
    }
  }
}
/* }}} */

static inline pinba_tag_report *pinba_get_tag_report(PINBA_SHARE *share) /* {{{ */
{
  return (pinba_tag_report *)pinba_map_get(D->tag_reports, share->index);
}
/* }}} */

static inline pinba_rtag_report *pinba_get_rtag_report(PINBA_SHARE *share) /* {{{ */
{
  return (pinba_rtag_report *)pinba_map_get(D->rtag_reports, share->index);
}
/* }}} */

static inline pinba_report *pinba_get_report(PINBA_SHARE *share) /* {{{ */
{
  return (pinba_report *)pinba_map_get(D->base_reports, share->index);
}
/* }}} */

#include "pinba_regenerate_report.h"

/* tag info */
static inline pinba_tag_report *pinba_regenerate_tag_info(PINBA_SHARE *share) /* {{{ */
{
  pinba_tag_report *report;

  report = (pinba_tag_report *)pinba_map_get(D->tag_reports, share->index);
  if (UNLIKELY(!report)) {
    pinba_tag *tag;
    /* no such report */

    tag = pinba_tag_get_by_name(share->params[0]);
    if (UNLIKELY(!tag)) {
      /* no such tag! */
      return nullptr;
    }

    report = (pinba_tag_report *)calloc(1, sizeof(pinba_tag_report));
    if (!report) {
      return nullptr;
    }

    report->tag_id = (int *)malloc(sizeof(int));
    if (!report->tag_id) {
      free(report);
      return nullptr;
    }

    pinba_parse_conditions(share, (pinba_std_report *)report);

    report->std.report_kind = PINBA_TAG_REPORT_KIND;
    report->std.type = PINBA_TABLE_TAG_INFO;
    report->std.index = strdup(share->index);
    report->std.time_interval = 1;
    report->std.results_cnt = 0;
    report->results = nullptr;
    report->tag_id[0] = tag->id;
    report->tags_cnt = 1;
    report->std.add_func = pinba_update_tag_info_add;
    report->std.delete_func = pinba_update_tag_info_delete;
    pthread_rwlock_init(&report->std.lock, nullptr);

    D->tag_reports = pinba_map_add(D->tag_reports, share->index, report);

    if (pinba_array_add(&D->tag_reports_arr, report) < 0) {
      pinba_tag_report_dtor(report, 0);
      return nullptr;
    }

    if (!pinba_update_report_tables((pinba_std_report *)report, share->index)) {
      pinba_tag_report_dtor(report, 0);
      return nullptr;
    }
  }
  return report;
}
/* }}} */

/* tag2 info */
static inline pinba_tag_report *pinba_regenerate_tag2_info(PINBA_SHARE *share) /* {{{ */
{
  pinba_tag_report *report;

  report = (pinba_tag_report *)pinba_map_get(D->tag_reports, share->index);
  if (UNLIKELY(!report)) {
    pinba_tag *tag1, *tag2;

    /* no such report */
    tag1 = pinba_tag_get_by_name(share->params[0]);
    if (UNLIKELY(!tag1)) {
      return nullptr;
    }

    tag2 = pinba_tag_get_by_name(share->params[1]);
    if (UNLIKELY(!tag2)) {
      return nullptr;
    }

    report = (pinba_tag_report *)calloc(1, sizeof(pinba_tag_report));
    if (UNLIKELY(!report)) {
      return nullptr;
    }

    report->tag_id = (int *)malloc(sizeof(int) * 2);
    if (!report->tag_id) {
      free(report);
      return nullptr;
    }

    pinba_parse_conditions(share, (pinba_std_report *)report);

    report->std.report_kind = PINBA_TAG_REPORT_KIND;
    report->std.type = PINBA_TABLE_TAG2_INFO;
    report->std.index = strdup(share->index);
    report->std.time_interval = 1;
    report->std.results_cnt = 0;
    report->results = nullptr;
    report->tag_id[0] = tag1->id;
    report->tag_id[1] = tag2->id;
    report->tags_cnt = 2;
    report->std.add_func = pinba_update_tag2_info_add;
    report->std.delete_func = pinba_update_tag2_info_delete;
    pthread_rwlock_init(&report->std.lock, nullptr);

    D->tag_reports = pinba_map_add(D->tag_reports, share->index, report);

    if (pinba_array_add(&D->tag_reports_arr, report) < 0) {
      pinba_tag_report_dtor(report, 0);
      return nullptr;
    }

    if (!pinba_update_report_tables((pinba_std_report *)report, share->index)) {
      pinba_tag_report_dtor(report, 0);
      return nullptr;
    }
  }
  return report;
}
/* }}} */

/* tag report */
static inline pinba_tag_report *pinba_regenerate_tag_report(PINBA_SHARE *share) /* {{{ */
{
  pinba_tag_report *report;

  report = (pinba_tag_report *)pinba_map_get(D->tag_reports, share->index);
  if (UNLIKELY(!report)) {
    pinba_tag *tag;

    /* no such report */
    tag = pinba_tag_get_by_name(share->params[0]);
    if (UNLIKELY(!tag)) {
      /* no such tag! */
      return nullptr;
    }

    report = (pinba_tag_report *)calloc(1, sizeof(pinba_tag_report));
    if (UNLIKELY(!report)) {
      return nullptr;
    }

    report->tag_id = (int *)malloc(sizeof(int));
    if (!report->tag_id) {
      free(report);
      return nullptr;
    }

    pinba_parse_conditions(share, (pinba_std_report *)report);

    report->std.flags |= PINBA_REPORT_INDEXED;
    report->std.report_kind = PINBA_TAG_REPORT_KIND;
    report->std.type = PINBA_TABLE_TAG_REPORT;
    report->std.index = strdup(share->index);
    report->std.time_interval = 1;
    report->std.results_cnt = 0;
    report->results = nullptr;
    report->tag_id[0] = tag->id;
    report->tags_cnt = 1;
    report->std.add_func = pinba_update_tag_report_add;
    report->std.delete_func = pinba_update_tag_report_delete;
    pthread_rwlock_init(&report->std.lock, nullptr);

    D->tag_reports = pinba_map_add(D->tag_reports, share->index, report);

    if (pinba_array_add(&D->tag_reports_arr, report) < 0) {
      pinba_tag_report_dtor(report, 0);
      return nullptr;
    }

    if (!pinba_update_report_tables((pinba_std_report *)report, share->index)) {
      pinba_tag_report_dtor(report, 0);
      return nullptr;
    }
  }
  return report;
}
/* }}} */

/* tag2 report */
static inline pinba_tag_report *pinba_regenerate_tag2_report(PINBA_SHARE *share) /* {{{ */
{
  pinba_tag_report *report;

  report = (pinba_tag_report *)pinba_map_get(D->tag_reports, share->index);
  if (UNLIKELY(!report)) {
    pinba_tag *tag1, *tag2;

    /* no such report */
    tag1 = pinba_tag_get_by_name(share->params[0]);
    if (UNLIKELY(!tag1)) {
      return nullptr;
    }

    tag2 = pinba_tag_get_by_name(share->params[1]);
    if (UNLIKELY(!tag2)) {
      return nullptr;
    }

    report = (pinba_tag_report *)calloc(1, sizeof(pinba_tag_report));
    if (UNLIKELY(!report)) {
      return nullptr;
    }

    report->tag_id = (int *)malloc(sizeof(int) * 2);
    if (!report->tag_id) {
      free(report);
      return nullptr;
    }

    pinba_parse_conditions(share, (pinba_std_report *)report);

    report->std.flags |= PINBA_REPORT_INDEXED;
    report->std.report_kind = PINBA_TAG_REPORT_KIND;
    report->std.type = PINBA_TABLE_TAG2_REPORT;
    report->std.index = strdup(share->index);
    report->std.time_interval = 1;
    report->std.results_cnt = 0;
    report->results = nullptr;
    report->tag_id[0] = tag1->id;
    report->tag_id[1] = tag2->id;
    report->tags_cnt = 2;
    report->std.add_func = pinba_update_tag2_report_add;
    report->std.delete_func = pinba_update_tag2_report_delete;
    pthread_rwlock_init(&report->std.lock, nullptr);

    D->tag_reports = pinba_map_add(D->tag_reports, share->index, report);

    if (pinba_array_add(&D->tag_reports_arr, report) < 0) {
      pinba_tag_report_dtor(report, 0);
      return nullptr;
    }

    if (!pinba_update_report_tables((pinba_std_report *)report, share->index)) {
      pinba_tag_report_dtor(report, 0);
      return nullptr;
    }
  }
  return report;
}
/* }}} */

/* tag report2 */
static inline pinba_tag_report *pinba_regenerate_tag_report2(PINBA_SHARE *share) /* {{{ */
{
  pinba_tag_report *report;

  report = (pinba_tag_report *)pinba_map_get(D->tag_reports, share->index);
  if (UNLIKELY(!report)) {
    pinba_tag *tag;

    /* no such report */
    tag = pinba_tag_get_by_name(share->params[0]);
    if (UNLIKELY(!tag)) {
      /* no such tag! */
      return nullptr;
    }

    report = (pinba_tag_report *)calloc(1, sizeof(pinba_tag_report));
    if (UNLIKELY(!report)) {
      return nullptr;
    }

    report->tag_id = (int *)malloc(sizeof(int));
    if (!report->tag_id) {
      free(report);
      return nullptr;
    }

    pinba_parse_conditions(share, (pinba_std_report *)report);

    report->std.flags |= PINBA_REPORT_INDEXED;
    report->std.report_kind = PINBA_TAG_REPORT_KIND;
    report->std.type = PINBA_TABLE_TAG_REPORT2;
    report->std.index = strdup(share->index);
    report->std.time_interval = 1;
    report->std.results_cnt = 0;
    report->results = nullptr;
    report->tag_id[0] = tag->id;
    report->tags_cnt = 1;
    report->std.add_func = pinba_update_tag_report2_add;
    report->std.delete_func = pinba_update_tag_report2_delete;
    pthread_rwlock_init(&report->std.lock, nullptr);

    D->tag_reports = pinba_map_add(D->tag_reports, share->index, report);

    if (pinba_array_add(&D->tag_reports_arr, report) < 0) {
      pinba_tag_report_dtor(report, 0);
      return nullptr;
    }

    if (!pinba_update_report_tables((pinba_std_report *)report, share->index)) {
      pinba_tag_report_dtor(report, 0);
      return nullptr;
    }
  }
  return report;
}
/* }}} */

/* tag2 report2 */
static inline pinba_tag_report *pinba_regenerate_tag2_report2(PINBA_SHARE *share) /* {{{ */
{
  pinba_tag_report *report;

  report = (pinba_tag_report *)pinba_map_get(D->tag_reports, share->index);
  if (UNLIKELY(!report)) {
    pinba_tag *tag1, *tag2;
    /* no such report */

    tag1 = pinba_tag_get_by_name(share->params[0]);
    if (UNLIKELY(!tag1)) {
      /* no such tag! */
      return nullptr;
    }

    tag2 = pinba_tag_get_by_name(share->params[1]);
    if (UNLIKELY(!tag2)) {
      /* no such tag! */
      return nullptr;
    }

    report = (pinba_tag_report *)calloc(1, sizeof(pinba_tag_report));
    if (UNLIKELY(!report)) {
      return nullptr;
    }

    report->tag_id = (int *)malloc(sizeof(int) * 2);
    if (!report->tag_id) {
      free(report);
      return nullptr;
    }

    pinba_parse_conditions(share, (pinba_std_report *)report);

    report->std.flags |= PINBA_REPORT_INDEXED;
    report->std.report_kind = PINBA_TAG_REPORT_KIND;
    report->std.type = PINBA_TABLE_TAG2_REPORT2;
    report->std.index = strdup(share->index);
    report->std.time_interval = 1;
    report->std.results_cnt = 0;
    report->results = nullptr;
    report->tag_id[0] = tag1->id;
    report->tag_id[1] = tag2->id;
    report->tags_cnt = 2;
    report->std.add_func = pinba_update_tag2_report2_add;
    report->std.delete_func = pinba_update_tag2_report2_delete;
    pthread_rwlock_init(&report->std.lock, nullptr);

    D->tag_reports = pinba_map_add(D->tag_reports, share->index, report);

    if (pinba_array_add(&D->tag_reports_arr, report) < 0) {
      pinba_tag_report_dtor(report, 0);
      return nullptr;
    }

    if (!pinba_update_report_tables((pinba_std_report *)report, share->index)) {
      pinba_tag_report_dtor(report, 0);
      return nullptr;
    }
  }
  return report;
}
/* }}} */

/* tagN_info */
static inline pinba_tag_report *pinba_regenerate_tagN_info(PINBA_SHARE *share) /* {{{ */
{
  pinba_tag_report *report;
  int *tag_id = nullptr;
  unsigned int i;

  report = (pinba_tag_report *)pinba_map_get(D->tag_reports, share->index);
  if (UNLIKELY(!report)) {
    pinba_tag *tag;

    tag_id = (int *)calloc(share->params_num, sizeof(int));
    if (!tag_id) {
      return nullptr;
    }

    for (i = 0; i < share->params_num; i++) {
      tag = pinba_tag_get_by_name(share->params[i]);
      if (UNLIKELY(!tag)) {
        /* no such tag! */
        free(tag_id);
        return nullptr;
      }

      tag_id[i] = tag->id;
    }

    report = (pinba_tag_report *)calloc(1, sizeof(pinba_tag_report));
    if (UNLIKELY(!report)) {
      free(tag_id);
      return nullptr;
    }

    pinba_parse_conditions(share, (pinba_std_report *)report);

    report->std.report_kind = PINBA_TAG_REPORT_KIND;
    report->std.type = PINBA_TABLE_TAGN_INFO;
    report->std.index = strdup(share->index);
    report->std.time_interval = 1;
    report->std.results_cnt = 0;
    report->results = nullptr;
    report->tag_id = tag_id;
    report->tags_cnt = share->params_num;
    report->std.add_func = pinba_update_tagN_info_add;
    report->std.delete_func = pinba_update_tagN_info_delete;
    report->index =
        (char *)malloc(PINBA_TAG_VALUE_SIZE * share->params_num + share->params_num + 1);
    if (!report->index) {
      free(tag_id);
      free(report);
      return nullptr;
    }

    report->words = (pinba_word **)malloc(report->tags_cnt * sizeof(pinba_word *));
    if (!report->words) {
      free(report->std.index);
      free(report->index);
      free(tag_id);
      free(report);
      return nullptr;
    }

    pthread_rwlock_init(&report->std.lock, nullptr);

    D->tag_reports = pinba_map_add(D->tag_reports, share->index, report);

    if (pinba_array_add(&D->tag_reports_arr, report) < 0) {
      pinba_tag_report_dtor(report, 0);
      return nullptr;
    }

    if (!pinba_update_report_tables((pinba_std_report *)report, share->index)) {
      pinba_tag_report_dtor(report, 0);
      return nullptr;
    }
  }
  return report;
}
/* }}} */

/* tagN_report */
static inline pinba_tag_report *pinba_regenerate_tagN_report(PINBA_SHARE *share) /* {{{ */
{
  pinba_tag_report *report;
  int *tag_id = nullptr;
  unsigned int i;

  report = (pinba_tag_report *)pinba_map_get(D->tag_reports, share->index);
  if (UNLIKELY(!report)) {
    pinba_tag *tag;

    tag_id = (int *)calloc(share->params_num, sizeof(int));
    if (!tag_id) {
      return nullptr;
    }

    for (i = 0; i < share->params_num; i++) {
      tag = pinba_tag_get_by_name(share->params[i]);
      if (UNLIKELY(!tag)) {
        /* no such tag! */
        free(tag_id);
        return nullptr;
      }
      tag_id[i] = tag->id;
    }

    report = (pinba_tag_report *)calloc(1, sizeof(pinba_tag_report));
    if (UNLIKELY(!report)) {
      free(tag_id);
      return nullptr;
    }

    pinba_parse_conditions(share, (pinba_std_report *)report);

    report->std.flags |= PINBA_REPORT_INDEXED;
    report->std.report_kind = PINBA_TAG_REPORT_KIND;
    report->std.type = PINBA_TABLE_TAGN_REPORT;
    report->std.index = strdup(share->index);
    report->std.time_interval = 1;
    report->std.results_cnt = 0;
    report->results = nullptr;
    report->tag_id = tag_id;
    report->tags_cnt = share->params_num;
    report->std.add_func = pinba_update_tagN_report_add;
    report->std.delete_func = pinba_update_tagN_report_delete;
    report->index =
        (char *)malloc(PINBA_TAG_VALUE_SIZE * share->params_num + share->params_num + 1);
    if (!report->index) {
      free(tag_id);
      free(report);
      return nullptr;
    }

    report->words = (pinba_word **)malloc(report->tags_cnt * sizeof(pinba_word *));
    if (!report->words) {
      free(tag_id);
      free(report->std.index);
      free(report->index);
      free(report);
      return nullptr;
    }

    pthread_rwlock_init(&report->std.lock, nullptr);

    D->tag_reports = pinba_map_add(D->tag_reports, share->index, report);

    if (pinba_array_add(&D->tag_reports_arr, report) < 0) {
      pinba_tag_report_dtor(report, 0);
      return nullptr;
    }

    if (!pinba_update_report_tables((pinba_std_report *)report, share->index)) {
      pinba_tag_report_dtor(report, 0);
      return nullptr;
    }
  }
  return report;
}
/* }}} */

/* tagN_report2 */
static inline pinba_tag_report *pinba_regenerate_tagN_report2(PINBA_SHARE *share) /* {{{ */
{
  pinba_tag_report *report;
  int *tag_id = nullptr;
  unsigned int i;

  report = (pinba_tag_report *)pinba_map_get(D->tag_reports, share->index);
  if (UNLIKELY(!report)) {
    pinba_tag *tag;

    tag_id = (int *)calloc(share->params_num, sizeof(int));
    if (!tag_id) {
      return nullptr;
    }

    for (i = 0; i < share->params_num; i++) {
      tag = pinba_tag_get_by_name(share->params[i]);
      if (UNLIKELY(!tag)) {
        /* no such tag! */
        free(tag_id);
        return nullptr;
      }
      tag_id[i] = tag->id;
    }

    report = (pinba_tag_report *)calloc(1, sizeof(pinba_tag_report));
    if (UNLIKELY(!report)) {
      free(tag_id);
      return nullptr;
    }

    pinba_parse_conditions(share, (pinba_std_report *)report);

    report->std.flags |= PINBA_REPORT_INDEXED;
    report->std.report_kind = PINBA_TAG_REPORT_KIND;
    report->std.type = PINBA_TABLE_TAGN_REPORT2;
    report->std.time_interval = 1;
    report->std.results_cnt = 0;
    report->results = nullptr;
    report->tag_id = tag_id;
    report->tags_cnt = share->params_num;
    report->std.add_func = pinba_update_tagN_report2_add;
    report->std.delete_func = pinba_update_tagN_report2_delete;
    report->index =
        (char *)malloc(PINBA_TAG_VALUE_SIZE * share->params_num + share->params_num + 1);
    if (!report->index) {
      free(tag_id);
      free(report);
      return nullptr;
    }

    report->words = (pinba_word **)malloc(report->tags_cnt * sizeof(pinba_word *));
    if (!report->words) {
      free(tag_id);
      free(report->std.index);
      free(report->index);
      free(report);
      return nullptr;
    }

    pthread_rwlock_init(&report->std.lock, nullptr);

    D->tag_reports = pinba_map_add(D->tag_reports, share->index, report);

    if (pinba_array_add(&D->tag_reports_arr, report) < 0) {
      pinba_tag_report_dtor(report, 0);
      return nullptr;
    }

    if (!pinba_update_report_tables((pinba_std_report *)report, share->index)) {
      pinba_tag_report_dtor(report, 0);
      return nullptr;
    }
  }
  return report;
}
/* }}} */

/* rtag info */
static inline pinba_rtag_report *pinba_regenerate_rtag_info(PINBA_SHARE *share) /* {{{ */
{
  pinba_rtag_report *report;
  pinba_word_owner word;

  report = (pinba_rtag_report *)pinba_map_get(D->rtag_reports, share->index);
  if (UNLIKELY(!report)) {
    word.reset(pinba_dictionary_lookup(&D->dictionary, &D->words_lock, share->params[0]));
    if (UNLIKELY(!word)) {
      /* no such tag! */
      return nullptr;
    }

    report = (pinba_rtag_report *)calloc(1, sizeof(pinba_rtag_report));
    if (!report) {
      return nullptr;
    }

    report->tags = (pinba_word **)malloc(sizeof(pinba_word *));
    if (!report->tags) {
      free(report);
      return nullptr;
    }

    pinba_parse_conditions(share, (pinba_std_report *)report);

    report->std.report_kind = PINBA_RTAG_REPORT_KIND;
    report->std.type = PINBA_TABLE_RTAG_INFO;
    report->std.index = strdup(share->index);
    report->std.time_interval = 1;
    report->std.results_cnt = 0;
    report->results = nullptr;
    report->tags[0] = word.release();
    report->tags_cnt = 1;
    report->std.add_func = pinba_update_rtag_info_add;
    report->std.delete_func = pinba_update_rtag_info_delete;
    pthread_rwlock_init(&report->std.lock, nullptr);

    D->rtag_reports = pinba_map_add(D->rtag_reports, share->index, report);

    if (pinba_array_add(&D->rtag_reports_arr, report) < 0) {
      pinba_rtag_report_dtor(report, 0);
      return nullptr;
    }

    if (!pinba_update_report_tables((pinba_std_report *)report, share->index)) {
      pinba_rtag_report_dtor(report, 0);
      return nullptr;
    }
  }
  return report;
}
/* }}} */

/* rtag2 info */
static inline pinba_rtag_report *pinba_regenerate_rtag2_info(PINBA_SHARE *share) /* {{{ */
{
  pinba_rtag_report *report;
  pinba_word_owner word1, word2;

  report = (pinba_rtag_report *)pinba_map_get(D->rtag_reports, share->index);
  if (UNLIKELY(!report)) {
    word1.reset(pinba_dictionary_lookup(&D->dictionary, &D->words_lock, share->params[0]));
    if (UNLIKELY(!word1)) {
      /* no such tag! */
      return nullptr;
    }

    word2.reset(pinba_dictionary_lookup(&D->dictionary, &D->words_lock, share->params[1]));
    if (UNLIKELY(!word2)) {
      /* no such tag! */
      return nullptr;
    }

    report = (pinba_rtag_report *)calloc(1, sizeof(pinba_rtag_report));
    if (!report) {
      return nullptr;
    }

    report->tags = (pinba_word **)malloc(sizeof(pinba_word *) * 2);
    if (!report->tags) {
      free(report);
      return nullptr;
    }

    pinba_parse_conditions(share, (pinba_std_report *)report);

    report->std.report_kind = PINBA_RTAG_REPORT_KIND;
    report->std.type = PINBA_TABLE_RTAG2_INFO;
    report->std.index = strdup(share->index);
    report->std.time_interval = 1;
    report->std.results_cnt = 0;
    report->results = nullptr;
    report->tags[0] = word1.release();
    report->tags[1] = word2.release();
    report->tags_cnt = 2;
    report->std.add_func = pinba_update_rtag2_info_add;
    report->std.delete_func = pinba_update_rtag2_info_delete;
    pthread_rwlock_init(&report->std.lock, nullptr);

    D->rtag_reports = pinba_map_add(D->rtag_reports, share->index, report);

    if (pinba_array_add(&D->rtag_reports_arr, report) < 0) {
      pinba_rtag_report_dtor(report, 0);
      return nullptr;
    }

    if (!pinba_update_report_tables((pinba_std_report *)report, share->index)) {
      pinba_rtag_report_dtor(report, 0);
      return nullptr;
    }
  }
  return report;
}
/* }}} */

/* rtagN info */
static inline pinba_rtag_report *pinba_regenerate_rtagN_info(PINBA_SHARE *share) /* {{{ */
{
  const unsigned int tags_cnt = share->params_num;
  pinba_rtag_report *report;
  unsigned int i;
  pinba_words_owner tags(nullptr, pinba_words_releaser{tags_cnt});

  report = (pinba_rtag_report *)pinba_map_get(D->rtag_reports, share->index);
  if (UNLIKELY(!report)) {
    tags.reset((pinba_word **)calloc(tags_cnt, sizeof(pinba_word *)));
    if (!tags) {
      return nullptr;
    }

    for (i = 0; i < tags_cnt; i++) {
      tags.get()[i] = pinba_dictionary_lookup(&D->dictionary, &D->words_lock, share->params[i]);
      if (UNLIKELY(!tags.get()[i])) {
        /* tag not found */
        return nullptr;
      }
    }

    report = (pinba_rtag_report *)calloc(1, sizeof(pinba_rtag_report));
    if (!report) {
      return nullptr;
    }

    report->values = (pinba_word **)malloc(sizeof(pinba_word *) * tags_cnt);
    if (!report->values) {
      free(report);
      return nullptr;
    }

    pinba_parse_conditions(share, (pinba_std_report *)report);

    report->std.report_kind = PINBA_RTAG_REPORT_KIND;
    report->std.type = PINBA_TABLE_RTAGN_INFO;
    report->std.index = strdup(share->index);
    report->std.time_interval = 1;
    report->std.results_cnt = 0;
    report->results = nullptr;
    report->tags = tags.release();
    report->tags_cnt = tags_cnt;
    report->std.add_func = pinba_update_rtagN_info_add;
    report->std.delete_func = pinba_update_rtagN_info_delete;

    report->index = (char *)malloc(PINBA_TAG_VALUE_SIZE * tags_cnt + tags_cnt + 1);
    if (!report->index) {
      pinba_std_report_dtor(report);
      free(report->values);
      pinba_words_release(report->tags, report->tags_cnt);
      free(report->tags);
      free(report);
      return nullptr;
    }

    pthread_rwlock_init(&report->std.lock, nullptr);

    D->rtag_reports = pinba_map_add(D->rtag_reports, share->index, report);

    if (pinba_array_add(&D->rtag_reports_arr, report) < 0) {
      pinba_rtag_report_dtor(report, 0);
      return nullptr;
    }

    if (!pinba_update_report_tables((pinba_std_report *)report, share->index)) {
      pinba_rtag_report_dtor(report, 0);
      return nullptr;
    }
  }
  return report;
}
/* }}} */

/* rtag report */
static inline pinba_rtag_report *pinba_regenerate_rtag_report(PINBA_SHARE *share) /* {{{ */
{
  pinba_rtag_report *report;
  pinba_word_owner word;

  report = (pinba_rtag_report *)pinba_map_get(D->rtag_reports, share->index);
  if (UNLIKELY(!report)) {
    word.reset(pinba_dictionary_lookup(&D->dictionary, &D->words_lock, share->params[0]));
    if (UNLIKELY(!word)) {
      /* no such tag! */
      return nullptr;
    }

    report = (pinba_rtag_report *)calloc(1, sizeof(pinba_rtag_report));
    if (!report) {
      return nullptr;
    }

    report->tags = (pinba_word **)malloc(sizeof(pinba_word *));
    if (!report->tags) {
      free(report);
      return nullptr;
    }

    pinba_parse_conditions(share, (pinba_std_report *)report);

    report->std.flags |= PINBA_REPORT_INDEXED;
    report->std.report_kind = PINBA_RTAG_REPORT_KIND;
    report->std.type = PINBA_TABLE_RTAG_REPORT;
    report->std.index = strdup(share->index);
    report->std.time_interval = 1;
    report->std.results_cnt = 0;
    report->results = nullptr;
    report->tags[0] = word.release();
    report->tags_cnt = 1;
    report->std.add_func = pinba_update_rtag_report_add;
    report->std.delete_func = pinba_update_rtag_report_delete;
    pthread_rwlock_init(&report->std.lock, nullptr);

    D->rtag_reports = pinba_map_add(D->rtag_reports, share->index, report);

    if (pinba_array_add(&D->rtag_reports_arr, report) < 0) {
      pinba_rtag_report_dtor(report, 0);
      return nullptr;
    }

    if (!pinba_update_report_tables((pinba_std_report *)report, share->index)) {
      pinba_rtag_report_dtor(report, 0);
      return nullptr;
    }
  }
  return report;
}
/* }}} */

/* rtag2 report */
static inline pinba_rtag_report *pinba_regenerate_rtag2_report(PINBA_SHARE *share) /* {{{ */
{
  pinba_rtag_report *report;
  pinba_word_owner word1, word2;

  report = (pinba_rtag_report *)pinba_map_get(D->rtag_reports, share->index);
  if (UNLIKELY(!report)) {
    if (share->params_num < 2) {
      return nullptr;
    }
    word1.reset(pinba_dictionary_lookup(&D->dictionary, &D->words_lock, share->params[0]));
    if (UNLIKELY(!word1)) {
      /* no such tag! */
      return nullptr;
    }

    word2.reset(pinba_dictionary_lookup(&D->dictionary, &D->words_lock, share->params[1]));
    if (UNLIKELY(!word2)) {
      /* no such tag! */
      return nullptr;
    }

    report = (pinba_rtag_report *)calloc(1, sizeof(pinba_rtag_report));
    if (!report) {
      return nullptr;
    }

    report->tags = (pinba_word **)malloc(sizeof(pinba_word *) * 2);
    if (!report->tags) {
      free(report);
      return nullptr;
    }

    pinba_parse_conditions(share, (pinba_std_report *)report);

    report->std.flags |= PINBA_REPORT_INDEXED;
    report->std.report_kind = PINBA_RTAG_REPORT_KIND;
    report->std.type = PINBA_TABLE_RTAG2_REPORT;
    report->std.index = strdup(share->index);
    report->std.time_interval = 1;
    report->std.results_cnt = 0;
    report->results = nullptr;
    report->tags[0] = word1.release();
    report->tags[1] = word2.release();
    report->tags_cnt = 2;
    report->std.add_func = pinba_update_rtag2_report_add;
    report->std.delete_func = pinba_update_rtag2_report_delete;
    pthread_rwlock_init(&report->std.lock, nullptr);

    D->rtag_reports = pinba_map_add(D->rtag_reports, share->index, report);

    if (pinba_array_add(&D->rtag_reports_arr, report) < 0) {
      pinba_rtag_report_dtor(report, 0);
      return nullptr;
    }

    if (!pinba_update_report_tables((pinba_std_report *)report, share->index)) {
      pinba_rtag_report_dtor(report, 0);
      return nullptr;
    }
  }
  return report;
}
/* }}} */

/* rtagN report */
static inline pinba_rtag_report *pinba_regenerate_rtagN_report(PINBA_SHARE *share) /* {{{ */
{
  const unsigned int tags_cnt = share->params_num;
  pinba_rtag_report *report;
  unsigned int i;
  pinba_words_owner tags(nullptr, pinba_words_releaser{tags_cnt});

  report = (pinba_rtag_report *)pinba_map_get(D->rtag_reports, share->index);
  if (UNLIKELY(!report)) {
    tags.reset((pinba_word **)calloc(tags_cnt, sizeof(pinba_word *)));
    if (!tags) {
      return nullptr;
    }

    for (i = 0; i < tags_cnt; i++) {
      tags.get()[i] = pinba_dictionary_lookup(&D->dictionary, &D->words_lock, share->params[i]);
      if (UNLIKELY(!tags.get()[i])) {
        /* tag not found */
        return nullptr;
      }
    }

    report = (pinba_rtag_report *)calloc(1, sizeof(pinba_rtag_report));
    if (!report) {
      return nullptr;
    }

    report->values = (pinba_word **)malloc(sizeof(pinba_word *) * tags_cnt);
    if (!report->values) {
      free(report);
      return nullptr;
    }

    pinba_parse_conditions(share, (pinba_std_report *)report);

    report->std.flags |= PINBA_REPORT_INDEXED;
    report->std.report_kind = PINBA_RTAG_REPORT_KIND;
    report->std.type = PINBA_TABLE_RTAGN_REPORT;
    report->std.index = strdup(share->index);
    report->std.time_interval = 1;
    report->std.results_cnt = 0;
    report->results = nullptr;
    report->tags = tags.release();
    report->tags_cnt = tags_cnt;
    report->std.add_func = pinba_update_rtagN_report_add;
    report->std.delete_func = pinba_update_rtagN_report_delete;

    report->index = (char *)malloc(PINBA_TAG_VALUE_SIZE * tags_cnt + tags_cnt + 1);
    if (!report->index) {
      pinba_std_report_dtor(report);
      free(report->values);
      pinba_words_release(report->tags, report->tags_cnt);
      free(report->tags);
      free(report);
      return nullptr;
    }

    pthread_rwlock_init(&report->std.lock, nullptr);

    D->rtag_reports = pinba_map_add(D->rtag_reports, share->index, report);

    if (pinba_array_add(&D->rtag_reports_arr, report) < 0) {
      pinba_rtag_report_dtor(report, 0);
      return nullptr;
    }

    if (!pinba_update_report_tables((pinba_std_report *)report, share->index)) {
      pinba_rtag_report_dtor(report, 0);
      return nullptr;
    }
  }
  return report;
}
/* }}} */

/* </reports> }}} */

/* <share functions> {{{ */

static PINBA_SHARE *get_share(const char *table_name, TABLE *table) /* {{{ */
{
  PINBA_SHARE *share;
  uint length;
  char *tmp_name;
  unsigned char type = PINBA_TABLE_UNKNOWN;
  char report_kind;

  pthread_mutex_lock(&D->share_mutex);
  length = (uint)strlen(table_name);

  auto share_it = pinba_open_tables.find(std::string(table_name, length));
  if (share_it == pinba_open_tables.end()) {
    if (!table->s) {
      pthread_mutex_unlock(&D->share_mutex);
      return nullptr;
    }

    type = pinba_get_table_type(table->s->comment.str, table->s->comment.length, &report_kind);
    if (type == PINBA_TABLE_UNKNOWN) {
      pthread_mutex_unlock(&D->share_mutex);
      return nullptr;
    }

    // Use one allocator for both allocation and release on MySQL and MariaDB.
    // The server's allocation-service symbols are not exported by all builds.
    if (length > SIZE_MAX - sizeof(*share) - 1 ||
        !(share = static_cast<PINBA_SHARE *>(calloc(1, sizeof(*share) + length + 1)))) {
      pthread_mutex_unlock(&D->share_mutex);
      return nullptr;
    }
    tmp_name = reinterpret_cast<char *>(share + 1);

    if (pinba_parse_params(table, type, share) < 0) {
      goto error;
    }

    share->table_type = type;
    share->use_count = 0;
    share->table_name_length = length;
    share->table_name = tmp_name;
    memcpy(share->table_name, table_name, length);
    share->table_name[length] = '\0';
    share->index[0] = '\0';

    pinba_open_tables.emplace(std::string(table_name, length), share);

    switch (report_kind) {
      case PINBA_TAG_REPORT_KIND:
      case PINBA_RTAG_REPORT_KIND:
        pinba_get_tag_report_id(share);
        break;
      default:
        pinba_get_report_id(share);
        break;
    }

    thr_lock_init(&share->lock);
  } else {
    share = share_it->second;
  }
  share->use_count++;
  pthread_mutex_unlock(&D->share_mutex);

  return share;

error:
  pinba_share_destroy(share);
  pthread_mutex_unlock(&D->share_mutex);
  free(share);

  return nullptr;
}
/* }}} */

static void pinba_share_destroy(PINBA_SHARE *share) /* {{{ */
{
  unsigned int i;

  if (share->params_num > 0) {
    for (i = 0; i < share->params_num; i++) {
      free(share->params[i]);
    }

    free(share->params);
    share->params = nullptr;
    share->params_num = 0;
  }

  if (share->cond_num > 0) {
    for (i = 0; i < share->cond_num; i++) {
      free(share->cond_names[i]);
      free(share->cond_values[i]);
    }

    free(share->cond_names);
    free(share->cond_values);
    share->cond_names = nullptr;
    share->cond_values = nullptr;
    share->cond_num = 0;
  }

  if (share->percentiles_num > 0) {
    free(share->percentiles);
    share->percentiles = nullptr;
    share->percentiles_num = 0;
  }
}
/* }}} */

static int free_share(PINBA_SHARE *share) /* {{{ */
{
  pthread_mutex_lock(&D->share_mutex);
  if (!--share->use_count) {
    pinba_share_destroy(share);
    pinba_open_tables.erase(std::string(share->table_name, share->table_name_length));
    thr_lock_delete(&share->lock);
    free(share);
  }
  pthread_mutex_unlock(&D->share_mutex);

  return 0;
}
/* }}} */

#ifdef MARIADB_BASE_VERSION
static handler *pinba_create_handler(handlerton *hton, TABLE_SHARE *table,
                                     MEM_ROOT *mem_root) /* {{{ */
{
  return new (mem_root) ha_pinba(hton, table);
}
#else
static handler *pinba_create_handler(handlerton *hton, TABLE_SHARE *table, bool partitioned,
                                     MEM_ROOT *mem_root) /* {{{ */
{
  (void)partitioned;
  return new (mem_root) ha_pinba(hton, table);
}
#endif
/* }}} */

ha_pinba::ha_pinba(handlerton *hton, TABLE_SHARE *table_arg) /* {{{ */
    : handler(hton, table_arg) {
  rec_buff = nullptr;
  alloced_rec_buff_length = 0;
  ref_length = sizeof(my_off_t);
}
/* }}} */

/* {{{ file extensions (none) */
static const char *ha_pinba_exts[] = {NullS};

const char **ha_pinba::bas_ext() const { return ha_pinba_exts; }
/* }}} */

#ifdef MARIADB_BASE_VERSION
int ha_pinba::open(const char *name, int mode, uint test_if_locked) /* {{{ */
{
  DBUG_ENTER("ha_pinba::open");
  (void)mode;
  (void)test_if_locked;
#else
int ha_pinba::open(const char *name, int mode, uint test_if_locked,
                   const dd::Table *table_def) /* {{{ */
{
  DBUG_ENTER("ha_pinba::open");
  (void)mode;
  (void)test_if_locked;
  (void)table_def;
#endif
  pinba_report_tables *report_tables;
  char *index_copy;

  if (!(share = get_share(name, table))) {
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);
  }

  pthread_mutex_lock(&D->share_mutex);
  report_tables = (pinba_report_tables *)pinba_map_get(D->reports_to_tables, share->index);
  if (!report_tables) {
    report_tables = (pinba_report_tables *)malloc(sizeof(pinba_report_tables));
    report_tables->std = nullptr;
    report_tables->tables = pinba_map_create();
    D->reports_to_tables = pinba_map_add(D->reports_to_tables, share->index, report_tables);
    report_tables->tables =
        pinba_map_add(report_tables->tables, name, pinba_table_type_to_ptr(share->table_type));
  } else {
    void *dummy;

    dummy = pinba_map_get(report_tables->tables, name);
    if (!dummy) {
      // Count SQL tables sharing a report, not cached handler instances.
      if (report_tables->std) {
        pthread_rwlock_wrlock(&report_tables->std->lock);
        report_tables->std->use_cnt++;
        pthread_rwlock_unlock(&report_tables->std->lock);
      }
      report_tables->tables =
          pinba_map_add(report_tables->tables, name, pinba_table_type_to_ptr(share->table_type));
    }
  }
  index_copy = (char *)pinba_map_get(D->tables_to_reports, name);
  if (!index_copy) {
    index_copy = strdup(share->index);
    D->tables_to_reports = pinba_map_add(D->tables_to_reports, name, (void *)index_copy);
  }

  pthread_mutex_unlock(&D->share_mutex);

  thr_lock_data_init(&share->lock, &lock, nullptr);
  DBUG_RETURN(0);
}
/* }}} */

int ha_pinba::close(void) /* {{{ */
{
  DBUG_ENTER("ha_pinba::close");
  release_tag_cursor();
  DBUG_RETURN(free_share(share));
}
/* }}} */

int ha_pinba::rename_table(const char *from, const char *to) /* {{{ */
{
  pthread_mutex_lock(&D->share_mutex);
  auto *index = static_cast<char *>(pinba_map_get(D->tables_to_reports, from));
  if (index) {
    auto *tables = static_cast<pinba_report_tables *>(pinba_map_get(D->reports_to_tables, index));
    if (pinba_map_get(D->tables_to_reports, to)) {
      pthread_mutex_unlock(&D->share_mutex);
      return HA_ERR_INTERNAL_ERROR;
    }
    if (tables) {
      const void *type = pinba_map_get(tables->tables, from);
      pinba_map_delete(tables->tables, from);
      tables->tables = pinba_map_add(tables->tables, to, type);
    }
    pinba_map_delete(D->tables_to_reports, from);
    D->tables_to_reports = pinba_map_add(D->tables_to_reports, to, index);
  }
  pthread_mutex_unlock(&D->share_mutex);
  return 0;
}
/* }}} */

int ha_pinba::delete_table(const char *name) /* {{{ */
{
  pinba_table_to_report_dtor(name);
  return 0;
}
/* }}} */

/* </share functions> }}} */

/* <index functions> {{{ */

int ha_pinba::index_init(uint keynr, bool) /* {{{ */
{
  DBUG_ENTER("ha_pinba::index_init");
  release_tag_cursor();
  active_index = keynr;

  if (active_index >= PINBA_MAX_KEYS) {
    DBUG_RETURN(HA_ERR_WRONG_INDEX);
  }

  this_index[active_index].position = 0;
  DBUG_RETURN(0);
}
/* }}} */

int ha_pinba::index_read(unsigned char *buf, const unsigned char *key, uint key_len,
                         enum ha_rkey_function) /* {{{ */
{
  DBUG_ENTER("ha_pinba::index_read");
  int ret;

  if (active_index >= PINBA_MAX_KEYS) {
    DBUG_RETURN(HA_ERR_WRONG_INDEX);
  }

  this_index[active_index].subindex.val = nullptr;
  this_index[active_index].position = 0;
  ret = read_row_by_key(buf, active_index, key, key_len, 1);
  if (!ret) {
    this_index[active_index].position++;
  }
  DBUG_RETURN(ret);
}
/* }}} */

int ha_pinba::index_next(unsigned char *buf) /* {{{ */
{
  DBUG_ENTER("ha_pinba::index_next");
  int ret;

  if (active_index >= PINBA_MAX_KEYS) {
    DBUG_RETURN(HA_ERR_WRONG_INDEX);
  }

  ret = read_next_row(buf, active_index, true);
  if (!ret) {
    this_index[active_index].position++;
  }
  DBUG_RETURN(ret);
}
/* }}} */

int ha_pinba::index_prev(unsigned char *buf) /* {{{ */
{
  DBUG_ENTER("ha_pinba::index_prev");
  int ret;

  if (active_index >= PINBA_MAX_KEYS) {
    DBUG_RETURN(HA_ERR_WRONG_INDEX);
  }

  ret = read_next_row(buf, active_index, true);
  if (!ret) {
    this_index[active_index].position--;
  }
  DBUG_RETURN(ret);
}
/* }}} */

int ha_pinba::index_first(unsigned char *buf) /* {{{ */
{
  DBUG_ENTER("ha_pinba::index_first");
  int ret;

  if (active_index >= PINBA_MAX_KEYS) {
    DBUG_RETURN(HA_ERR_WRONG_INDEX);
  }

  this_index[active_index].position = 0;
  ret = read_index_first(buf, active_index);
  if (!ret) {
    this_index[active_index].position++;
  }
  DBUG_RETURN(ret);
}
/* }}} */

/* </index  functions> }}} */

/* <table scan functions> {{{ */

int ha_pinba::rnd_init(bool) /* {{{ */
{
  int i;

  DBUG_ENTER("ha_pinba::rnd_init");
  release_tag_cursor();

  for (i = 0; i < PINBA_MAX_KEYS; i++) {
    memset(&this_index[i], 0, sizeof(pinba_index_st));
  }

  switch (share->table_type) {
    case PINBA_TABLE_REQUEST:
    case PINBA_TABLE_TIMER:
    case PINBA_TABLE_TIMERTAG:
      this_index[0].ival = -1;
      this_index[0].position = -1;
      break;
  }

  DBUG_RETURN(0);
}
/* }}} */

int ha_pinba::rnd_end() /* {{{ */
{
  DBUG_ENTER("ha_pinba::rnd_end");
  release_tag_cursor();

  switch (share->table_type) {
    case PINBA_TABLE_REQUEST:
    case PINBA_TABLE_TAG:
    case PINBA_TABLE_TIMER:
    case PINBA_TABLE_TIMERTAG:
      DBUG_RETURN(0);
  }

  /* Theoretically the number of records in the report may have grown
     when we were reading it, so we won't reach the end of the array and
     the index value may leak.
     Hence this check. */
  if (this_index[0].str.val != nullptr) {
    free(this_index[0].str.val);
    this_index[0].str.val = nullptr;
  }
  if (this_index[0].subindex.val != nullptr) {
    free(this_index[0].subindex.val);
    this_index[0].subindex.val = nullptr;
  }

  DBUG_RETURN(0);
}
/* }}} */

int ha_pinba::rnd_next(unsigned char *buf) /* {{{ */
{
  int ret;

  DBUG_ENTER("ha_pinba::rnd_next");

  ret = read_next_row(buf, 0, false);
  DBUG_RETURN(ret);
}
/* }}} */

int ha_pinba::rnd_pos(unsigned char *buf, unsigned char *pos) /* {{{ */
{
  int ret;
  DBUG_ENTER("ha_pinba::rnd_pos");

  ret = read_row_by_pos(buf, my_get_ptr(pos, ref_length));
  DBUG_RETURN(ret);
}
/* }}} */

/* </table scan functions> }}} */

/* read wrappers for all table types */
int ha_pinba::read_index_first(unsigned char *buf, uint active_index) /* {{{ */
{
  DBUG_ENTER("ha_pinba::read_index_first");
  int ret = HA_ERR_INTERNAL_ERROR;
  pinba_pool *p = &D->request_pool;
  pinba_pool *timer_pool = &D->timer_pool;

  if (active_index >= PINBA_MAX_KEYS) {
    DBUG_RETURN(HA_ERR_WRONG_INDEX);
  }

  switch (share->table_type) {
    case PINBA_TABLE_REQUEST:
      if (active_index > 0) {
        ret = HA_ERR_WRONG_INDEX;
        goto failure;
      }

      this_index[0].ival = p->out;
      this_index[0].position = p->out;

      ret = requests_fetch_row(buf, this_index[0].ival, &(this_index[0].position), 1);
      this_index[0].ival = this_index[0].position;
      break;
    case PINBA_TABLE_TIMER:
      if (active_index == 0) {
        this_index[active_index].ival = timer_pool->out;
        this_index[active_index].position = 0;

        ret = timers_fetch_row(buf, this_index[active_index].ival, &(this_index[active_index].ival),
                               1);
      } else if (active_index == 1) {
        this_index[active_index].ival = p->out;
        this_index[active_index].position = 0;
        ret = timers_fetch_row_by_request_id(buf, this_index[active_index].ival,
                                             &(this_index[active_index].ival));
      } else {
        ret = HA_ERR_WRONG_INDEX;
        goto failure;
      }
      break;
    case PINBA_TABLE_TAG:
      if (active_index == 0) {
        this_index[active_index].ival = 0;
        this_index[active_index].position = 0;

        ret = tags_fetch_row(buf, this_index[active_index].ival, &(this_index[active_index].ival));
      } else if (active_index == 1) {
        char index[PINBA_TAG_NAME_SIZE] = {0};
        pinba_tag *tag;

        if (this_index[active_index].str.val) {
          free(this_index[active_index].str.val);
          this_index[active_index].str.val = nullptr;
          this_index[active_index].str.len = 0;
        }

        pthread_rwlock_rdlock(&D->collector_lock);
        tag = pinba_tag_next_name(index, sizeof(index), true);
        pin_tag_cursor(tag);
        pthread_rwlock_unlock(&D->collector_lock);
        if (!tag) {
          ret = HA_ERR_END_OF_FILE;
          goto failure;
        }

        free(this_index[active_index].str.val);
        this_index[active_index].str.len = strlen(index);
        this_index[active_index].str.val = strdup(index);
        ret = tags_fetch_row_by_name(buf, this_index[active_index].str.val);
      } else {
        ret = HA_ERR_WRONG_INDEX;
        goto failure;
      }
      break;
    case PINBA_TABLE_TIMERTAG:
      if (active_index == 0) {
        this_index[active_index].ival = timer_pool->out;
        this_index[active_index].position = 0;
        ret = tag_values_fetch_by_timer_id(buf);
      } else {
        ret = HA_ERR_WRONG_INDEX;
        goto failure;
      }
      break;
    case PINBA_TABLE_TAG_REPORT:
      if (active_index == 0) {
        char index[PINBA_SCRIPT_NAME_SIZE + 1] = {0};
        pinba_tag_report *report;

        // Registration grows tag_reports_arr; collector_lock orders it against
        // the ingest/expiration job-buffer preflight and descriptor GC.
        pthread_rwlock_rdlock(&D->collector_lock);
        pthread_rwlock_wrlock(&D->tag_reports_lock);
        report = pinba_get_tag_report(share);

        if (!report) {
          report = pinba_regenerate_tag_report(share);
        }
        pthread_rwlock_unlock(&D->collector_lock);

        if (this_index[active_index].str.val) {
          free(this_index[active_index].str.val);
          this_index[active_index].str.val = nullptr;
          this_index[active_index].str.len = 0;
        }

        if (this_index[active_index].subindex.val) {
          free(this_index[active_index].subindex.val);
          this_index[active_index].subindex.val = nullptr;
        }

        if (report) {
          void *data;
          pthread_rwlock_rdlock(&report->std.lock);

          data = pinba_map_first(report->results, index);
          if (data) {
            this_index[active_index].str.len = strlen(index);
            this_index[active_index].str.val = strdup(index);
            ret = tag_report_fetch_row_by_script(buf, this_index[active_index].str.val,
                                                 this_index[active_index].str.len);
          } else {
            ret = HA_ERR_END_OF_FILE;
          }

          pthread_rwlock_unlock(&report->std.lock);
        } else {
          ret = HA_ERR_END_OF_FILE;
        }

        pthread_rwlock_unlock(&D->tag_reports_lock);
      } else {
        ret = HA_ERR_WRONG_INDEX;
        goto failure;
      }
      break;
    case PINBA_TABLE_TAG2_REPORT:
      if (active_index == 0) {
        char index[PINBA_SCRIPT_NAME_SIZE + 1] = {0};
        pinba_tag_report *report;

        // Registration grows tag_reports_arr; collector_lock orders it against
        // the ingest/expiration job-buffer preflight and descriptor GC.
        pthread_rwlock_rdlock(&D->collector_lock);
        pthread_rwlock_wrlock(&D->tag_reports_lock);
        report = pinba_get_tag_report(share);

        if (!report) {
          report = pinba_regenerate_tag2_report(share);
        }
        pthread_rwlock_unlock(&D->collector_lock);

        if (this_index[active_index].str.val) {
          free(this_index[active_index].str.val);
          this_index[active_index].str.val = nullptr;
          this_index[active_index].str.len = 0;
        }

        if (this_index[active_index].subindex.val) {
          free(this_index[active_index].subindex.val);
          this_index[active_index].subindex.val = nullptr;
        }

        if (report) {
          void *data;
          pthread_rwlock_rdlock(&report->std.lock);

          data = pinba_map_first(report->results, index);
          if (data) {
            this_index[active_index].str.len = strlen(index);
            this_index[active_index].str.val = strdup(index);
            ret = tag2_report_fetch_row_by_script(buf, this_index[active_index].str.val,
                                                  this_index[active_index].str.len);
          } else {
            ret = HA_ERR_END_OF_FILE;
          }

          pthread_rwlock_unlock(&report->std.lock);
        } else {
          ret = HA_ERR_END_OF_FILE;
        }

        pthread_rwlock_unlock(&D->tag_reports_lock);
      } else {
        ret = HA_ERR_WRONG_INDEX;
        goto failure;
      }
      break;
    case PINBA_TABLE_TAG_REPORT2:
      if (active_index == 0) {
        char index[PINBA_SCRIPT_NAME_SIZE + 1] = {0};
        pinba_tag_report *report;

        // Registration grows tag_reports_arr; collector_lock orders it against
        // the ingest/expiration job-buffer preflight and descriptor GC.
        pthread_rwlock_rdlock(&D->collector_lock);
        pthread_rwlock_wrlock(&D->tag_reports_lock);
        report = pinba_get_tag_report(share);

        if (!report) {
          report = pinba_regenerate_tag_report2(share);
        }
        pthread_rwlock_unlock(&D->collector_lock);

        if (this_index[active_index].str.val) {
          free(this_index[active_index].str.val);
          this_index[active_index].str.val = nullptr;
          this_index[active_index].str.len = 0;
        }

        if (this_index[active_index].subindex.val) {
          free(this_index[active_index].subindex.val);
          this_index[active_index].subindex.val = nullptr;
        }

        if (report) {
          void *data;
          pthread_rwlock_rdlock(&report->std.lock);

          data = pinba_map_first(report->results, index);
          if (data) {
            this_index[active_index].str.len = strlen(index);
            this_index[active_index].str.val = strdup(index);
            ret = tag_report2_fetch_row_by_script(buf, this_index[active_index].str.val,
                                                  this_index[active_index].str.len);
          } else {
            ret = HA_ERR_END_OF_FILE;
          }

          pthread_rwlock_unlock(&report->std.lock);
        } else {
          ret = HA_ERR_END_OF_FILE;
        }

        pthread_rwlock_unlock(&D->tag_reports_lock);
      } else {
        ret = HA_ERR_WRONG_INDEX;
        goto failure;
      }
      break;
    case PINBA_TABLE_TAG2_REPORT2:
      if (active_index == 0) {
        char index[PINBA_SCRIPT_NAME_SIZE + 1] = {0};
        pinba_tag_report *report;

        // Registration grows tag_reports_arr; collector_lock orders it against
        // the ingest/expiration job-buffer preflight and descriptor GC.
        pthread_rwlock_rdlock(&D->collector_lock);
        pthread_rwlock_wrlock(&D->tag_reports_lock);
        report = pinba_get_tag_report(share);

        if (!report) {
          report = pinba_regenerate_tag2_report2(share);
        }
        pthread_rwlock_unlock(&D->collector_lock);

        if (this_index[active_index].str.val) {
          free(this_index[active_index].str.val);
          this_index[active_index].str.val = nullptr;
          this_index[active_index].str.len = 0;
        }

        if (this_index[active_index].subindex.val) {
          free(this_index[active_index].subindex.val);
          this_index[active_index].subindex.val = nullptr;
        }

        if (report) {
          void *data;
          pthread_rwlock_rdlock(&report->std.lock);

          data = pinba_map_first(report->results, index);
          if (data) {
            this_index[active_index].str.len = strlen(index);
            this_index[active_index].str.val = strdup(index);
            ret = tag2_report2_fetch_row_by_script(buf, this_index[active_index].str.val,
                                                   this_index[active_index].str.len);
          } else {
            ret = HA_ERR_END_OF_FILE;
          }

          pthread_rwlock_unlock(&report->std.lock);
        } else {
          ret = HA_ERR_END_OF_FILE;
        }

        pthread_rwlock_unlock(&D->tag_reports_lock);
      } else {
        ret = HA_ERR_WRONG_INDEX;
        goto failure;
      }
      break;
    case PINBA_TABLE_TAGN_REPORT:
      if (active_index == 0) {
        char index[PINBA_SCRIPT_NAME_SIZE + 1] = {0};
        pinba_tag_report *report;

        // Registration grows tag_reports_arr; collector_lock orders it against
        // the ingest/expiration job-buffer preflight and descriptor GC.
        pthread_rwlock_rdlock(&D->collector_lock);
        pthread_rwlock_wrlock(&D->tag_reports_lock);
        report = pinba_get_tag_report(share);

        if (!report) {
          report = pinba_regenerate_tagN_report(share);
        }
        pthread_rwlock_unlock(&D->collector_lock);

        if (this_index[active_index].str.val) {
          free(this_index[active_index].str.val);
          this_index[active_index].str.val = nullptr;
          this_index[active_index].str.len = 0;
        }

        if (this_index[active_index].subindex.val) {
          free(this_index[active_index].subindex.val);
          this_index[active_index].subindex.val = nullptr;
        }

        if (report) {
          void *data;
          pthread_rwlock_rdlock(&report->std.lock);

          data = pinba_map_first(report->results, index);
          if (data) {
            this_index[active_index].str.len = strlen(index);
            this_index[active_index].str.val = strdup(index);
            ret = tagN_report_fetch_row_by_script(buf, this_index[active_index].str.val,
                                                  this_index[active_index].str.len);
          } else {
            ret = HA_ERR_END_OF_FILE;
          }

          pthread_rwlock_unlock(&report->std.lock);
        } else {
          ret = HA_ERR_END_OF_FILE;
        }

        pthread_rwlock_unlock(&D->tag_reports_lock);
      } else {
        ret = HA_ERR_WRONG_INDEX;
        goto failure;
      }
      break;
    case PINBA_TABLE_TAGN_REPORT2:
      if (active_index == 0) {
        char index[PINBA_SCRIPT_NAME_SIZE + 1] = {0};
        pinba_tag_report *report;

        // Registration grows tag_reports_arr; collector_lock orders it against
        // the ingest/expiration job-buffer preflight and descriptor GC.
        pthread_rwlock_rdlock(&D->collector_lock);
        pthread_rwlock_wrlock(&D->tag_reports_lock);
        report = pinba_get_tag_report(share);

        if (!report) {
          report = pinba_regenerate_tagN_report2(share);
        }
        pthread_rwlock_unlock(&D->collector_lock);

        if (this_index[active_index].str.val) {
          free(this_index[active_index].str.val);
          this_index[active_index].str.val = nullptr;
          this_index[active_index].str.len = 0;
        }

        if (this_index[active_index].subindex.val) {
          free(this_index[active_index].subindex.val);
          this_index[active_index].subindex.val = nullptr;
        }

        if (report) {
          void *data;
          pthread_rwlock_rdlock(&report->std.lock);

          data = pinba_map_first(report->results, index);
          if (data) {
            this_index[active_index].str.len = strlen(index);
            this_index[active_index].str.val = strdup(index);
            ret = tagN_report2_fetch_row_by_script(buf, this_index[active_index].str.val,
                                                   this_index[active_index].str.len);
          } else {
            ret = HA_ERR_END_OF_FILE;
          }

          pthread_rwlock_unlock(&report->std.lock);
        } else {
          ret = HA_ERR_END_OF_FILE;
        }

        pthread_rwlock_unlock(&D->tag_reports_lock);
      } else {
        ret = HA_ERR_WRONG_INDEX;
        goto failure;
      }
      break;

    case PINBA_TABLE_HISTOGRAM_VIEW:
      if (share->hv_table_type == PINBA_TABLE_REPORT_INFO) {
        ret = histogram_fetch_row(buf);
      } else {
        ret = HA_ERR_END_OF_FILE;
      }
      break;
    default:
      ret = HA_ERR_INTERNAL_ERROR;
      goto failure;
  }

failure:
  if (ret) {
    PINBA_SET_NO_ROW(table);
  } else {
    PINBA_SET_FOUND_ROW(table);
  }
  DBUG_RETURN(ret);
}
/* }}} */

int ha_pinba::read_row_by_key(unsigned char *buf, uint active_index, const unsigned char *key,
                              uint key_len, int exact) /* {{{ */
{
  DBUG_ENTER("ha_pinba::read_row_by_key");
  int ret = HA_ERR_INTERNAL_ERROR;
  pinba_pool *p = &D->request_pool;

  if (active_index >= PINBA_MAX_KEYS) {
    DBUG_RETURN(HA_ERR_WRONG_INDEX);
  }

  switch (share->table_type) {
    case PINBA_TABLE_REQUEST:
      if (active_index > 0) {
        ret = HA_ERR_WRONG_INDEX;
        goto failure;
      }

      if (!exact) {
        if (this_index[active_index].ival == (size_t)-1) {
          this_index[active_index].ival = p->out;
        }
      } else {
        memset(&(this_index[active_index].ival), 0, sizeof(this_index[active_index].ival));
        memcpy(&(this_index[active_index].ival), key, key_len);
      }
      ret = requests_fetch_row(buf, this_index[active_index].ival, nullptr, exact);
      if (!exact) {
        this_index[active_index].ival++;
      }
      break;
    case PINBA_TABLE_TIMER:
      if (active_index == 0) {
        memset(&(this_index[active_index].ival), 0, sizeof(this_index[active_index].ival));
        memcpy(&(this_index[active_index].ival), key, key_len);
        ret = timers_fetch_row(buf, this_index[active_index].ival, nullptr, exact);
      } else if (active_index == 1) {
        memset(&(this_index[active_index].ival), 0, sizeof(this_index[active_index].ival));
        memcpy(&(this_index[active_index].ival), key, key_len);
        ret = timers_fetch_row_by_request_id(buf, this_index[active_index].ival, nullptr);
      } else {
        ret = HA_ERR_WRONG_INDEX;
        goto failure;
      }
      break;
    case PINBA_TABLE_TAG:
      if (active_index == 0) {
        memset(&(this_index[active_index].ival), 0, sizeof(this_index[active_index].ival));
        memcpy(&(this_index[active_index].ival), key, key_len);
        ret = tags_fetch_row(buf, this_index[active_index].ival, &(this_index[0].position), exact);
        this_index[active_index].ival = this_index[0].position;
      } else if (active_index == 1) {
        memset(&(this_index[active_index]), 0, sizeof(this_index[active_index]));
        netstr_to_key(key, &this_index[active_index]);
        ret = tags_fetch_row_by_name(buf, this_index[active_index].str.val);
        free(this_index[active_index].str.val);
        this_index[active_index].str.val = nullptr;
      } else {
        ret = HA_ERR_WRONG_INDEX;
        goto failure;
      }
      break;
    case PINBA_TABLE_TIMERTAG:
      if (active_index == 0) {
        memset(&(this_index[active_index].ival), 0, sizeof(this_index[active_index].ival));
        memcpy(&(this_index[active_index].ival), key, key_len);
        ret = tag_values_fetch_by_timer_id(buf);
      } else {
        ret = HA_ERR_WRONG_INDEX;
        goto failure;
      }
      break;
    case PINBA_TABLE_HISTOGRAM_VIEW:
      if (share->hv_table_type == PINBA_TABLE_REPORT_INFO) {
        ret = histogram_fetch_row(buf);
      } else {
        if (active_index == 0) {
          memset(&(this_index[active_index].ival), 0, sizeof(this_index[active_index].ival));
          netstr_to_key(key, &this_index[active_index]);
          ret = histogram_fetch_row_by_key(buf, this_index[active_index].str.val,
                                           this_index[active_index].str.len);
        } else {
          ret = HA_ERR_WRONG_INDEX;
          goto failure;
        }
      }
      break;
    case PINBA_TABLE_TAG_REPORT:
      if (active_index == 0) {
        memset(&(this_index[active_index].ival), 0, sizeof(this_index[active_index].ival));
        netstr_to_key(key, &this_index[active_index]);
        ret = tag_report_fetch_row_by_script(buf, this_index[active_index].str.val,
                                             this_index[active_index].str.len);
      } else {
        ret = HA_ERR_WRONG_INDEX;
        goto failure;
      }
      break;
    case PINBA_TABLE_TAG2_REPORT:
      if (active_index == 0) {
        memset(&(this_index[active_index].ival), 0, sizeof(this_index[active_index].ival));
        netstr_to_key(key, &this_index[active_index]);
        ret = tag2_report_fetch_row_by_script(buf, this_index[active_index].str.val,
                                              this_index[active_index].str.len);
      } else {
        ret = HA_ERR_WRONG_INDEX;
        goto failure;
      }
      break;
    case PINBA_TABLE_TAG_REPORT2:
      if (active_index == 0) {
        memset(&(this_index[active_index].ival), 0, sizeof(this_index[active_index].ival));
        netstr_to_key(key, &this_index[active_index]);
        ret = tag_report2_fetch_row_by_script(buf, this_index[active_index].str.val,
                                              this_index[active_index].str.len);
      } else {
        ret = HA_ERR_WRONG_INDEX;
        goto failure;
      }
      break;
    case PINBA_TABLE_TAG2_REPORT2:
      if (active_index == 0) {
        memset(&(this_index[active_index].ival), 0, sizeof(this_index[active_index].ival));
        netstr_to_key(key, &this_index[active_index]);
        ret = tag2_report2_fetch_row_by_script(buf, this_index[active_index].str.val,
                                               this_index[active_index].str.len);
      } else {
        ret = HA_ERR_WRONG_INDEX;
        goto failure;
      }
      break;
    case PINBA_TABLE_TAGN_REPORT:
      if (active_index == 0) {
        memset(&(this_index[active_index].ival), 0, sizeof(this_index[active_index].ival));
        netstr_to_key(key, &this_index[active_index]);
        ret = tagN_report_fetch_row_by_script(buf, this_index[active_index].str.val,
                                              this_index[active_index].str.len);
      } else {
        ret = HA_ERR_WRONG_INDEX;
        goto failure;
      }
      break;
    case PINBA_TABLE_TAGN_REPORT2:
      if (active_index == 0) {
        memset(&(this_index[active_index].ival), 0, sizeof(this_index[active_index].ival));
        netstr_to_key(key, &this_index[active_index]);
        ret = tagN_report2_fetch_row_by_script(buf, this_index[active_index].str.val,
                                               this_index[active_index].str.len);
      } else {
        ret = HA_ERR_WRONG_INDEX;
        goto failure;
      }
      break;
    default:
      ret = HA_ERR_INTERNAL_ERROR;
      goto failure;
  }

failure:
  if (ret) {
    PINBA_SET_NO_ROW(table);
  } else {
    PINBA_SET_FOUND_ROW(table);
  }
  DBUG_RETURN(ret);
}
/* }}} */

int ha_pinba::read_row_by_pos(unsigned char *buf, my_off_t position) /* {{{ */
{
  DBUG_ENTER("ha_pinba::read_row_by_pos");
  int ret = HA_ERR_INTERNAL_ERROR;

  switch (share->table_type) {
    case PINBA_TABLE_REQUEST:
      ret = requests_fetch_row(buf, position, nullptr, 1);
      break;
    case PINBA_TABLE_TIMER:
      ret = timers_fetch_row(buf, position, nullptr, 1);
      break;
    case PINBA_TABLE_TAG:
      ret = tags_fetch_row(buf, position, nullptr, true);
      break;
    default:
      ret = HA_ERR_INTERNAL_ERROR;
      goto failure;
  }

  if (ret == HA_ERR_KEY_NOT_FOUND) {
    ret = HA_ERR_RECORD_DELETED;
  }

failure:
  if (ret) {
    PINBA_SET_NO_ROW(table);
  } else {
    PINBA_SET_FOUND_ROW(table);
  }
  DBUG_RETURN(ret);
}
/* }}} */

int ha_pinba::read_next_row(unsigned char *buf, uint active_index, bool by_key) /* {{{ */
{
  DBUG_ENTER("ha_pinba::read_next_row");
  int ret = HA_ERR_INTERNAL_ERROR;

  if (active_index >= PINBA_MAX_KEYS) {
    DBUG_RETURN(HA_ERR_WRONG_INDEX);
  }

  switch (share->table_type) {
    case PINBA_TABLE_REQUEST:
      if (active_index > 0) {
        ret = HA_ERR_WRONG_INDEX;
        goto failure;
      }

      ret = requests_fetch_row(buf, this_index[active_index].ival, &(this_index[0].position), 0);
      this_index[active_index].ival = this_index[0].position;
      break;
    case PINBA_TABLE_TIMER:
      if (active_index == 0) {
        ret = timers_fetch_row(buf, this_index[active_index].ival, &(this_index[active_index].ival),
                               0);
      } else if (active_index == 1) {
        ret = timers_fetch_row_by_request_id(buf, this_index[active_index].ival,
                                             &(this_index[active_index].ival));
      } else {
        ret = HA_ERR_WRONG_INDEX;
        goto failure;
      }
      break;
    case PINBA_TABLE_TAG:
      if (active_index == 0) {
        ret = tags_fetch_row(buf, this_index[active_index].ival, &(this_index[0].position));
        this_index[active_index].ival = this_index[0].position;
      } else if (active_index == 1) {
        pinba_tag *tag;
        char index[PINBA_TAG_NAME_SIZE] = {0};

        snprintf(index, sizeof(index), "%s", this_index[active_index].str.val);

        pthread_rwlock_rdlock(&D->collector_lock);
        tag = pinba_tag_next_name(index, sizeof(index), false);
        pin_tag_cursor(tag);
        pthread_rwlock_unlock(&D->collector_lock);
        if (!tag) {
          ret = HA_ERR_END_OF_FILE;
          goto failure;
        }

        free(this_index[active_index].str.val);
        this_index[active_index].str.len = strlen(index);
        this_index[active_index].str.val = strdup(index);
        ret = tags_fetch_row_by_name(buf, index);
      } else {
        ret = HA_ERR_WRONG_INDEX;
        goto failure;
      }
      break;
    case PINBA_TABLE_TIMERTAG:
      ret = tag_values_fetch_next(buf, &(this_index[0].ival), &(this_index[0].position));
      if (!by_key) {
        this_index[0].position++;
      }
      break;
    case PINBA_TABLE_HISTOGRAM_VIEW:
      if (share->hv_table_type == PINBA_TABLE_REPORT_INFO) {
        ret = histogram_fetch_row(buf);
      } else {
        if (by_key == 0) {
          ret = HA_ERR_END_OF_FILE;
        } else if (active_index == 0) {
          ret = histogram_fetch_row_by_key(buf, this_index[active_index].str.val,
                                           this_index[active_index].str.len);
        } else {
          ret = HA_ERR_WRONG_INDEX;
          goto failure;
        }
      }
      break;
    case PINBA_TABLE_STATUS:
      ret = status_fetch_row(buf);
      break;
    case PINBA_TABLE_ACTIVE_REPORTS:
      ret = active_reports_fetch_row(buf);
      break;
    case PINBA_TABLE_REPORT_INFO:
      ret = info_fetch_row(buf);
      break;
    case PINBA_TABLE_REPORT1:
      ret = report1_fetch_row(buf);
      break;
    case PINBA_TABLE_REPORT2:
      ret = report2_fetch_row(buf);
      break;
    case PINBA_TABLE_REPORT3:
      ret = report3_fetch_row(buf);
      break;
    case PINBA_TABLE_REPORT4:
      ret = report4_fetch_row(buf);
      break;
    case PINBA_TABLE_REPORT5:
      ret = report5_fetch_row(buf);
      break;
    case PINBA_TABLE_REPORT6:
      ret = report6_fetch_row(buf);
      break;
    case PINBA_TABLE_REPORT7:
      ret = report7_fetch_row(buf);
      break;
    case PINBA_TABLE_REPORT8:
      ret = report8_fetch_row(buf);
      break;
    case PINBA_TABLE_REPORT9:
      ret = report9_fetch_row(buf);
      break;
    case PINBA_TABLE_REPORT10:
      ret = report10_fetch_row(buf);
      break;
    case PINBA_TABLE_REPORT11:
      ret = report11_fetch_row(buf);
      break;
    case PINBA_TABLE_REPORT12:
      ret = report12_fetch_row(buf);
      break;
    case PINBA_TABLE_REPORT13:
      ret = report13_fetch_row(buf);
      break;
    case PINBA_TABLE_REPORT14:
      ret = report14_fetch_row(buf);
      break;
    case PINBA_TABLE_REPORT15:
      ret = report15_fetch_row(buf);
      break;
    case PINBA_TABLE_REPORT16:
      ret = report16_fetch_row(buf);
      break;
    case PINBA_TABLE_REPORT17:
      ret = report17_fetch_row(buf);
      break;
    case PINBA_TABLE_REPORT18:
      ret = report18_fetch_row(buf);
      break;
    case PINBA_TABLE_TAG_INFO:
      pthread_rwlock_rdlock(&D->tag_reports_lock);
      ret = tag_info_fetch_row(buf);
      pthread_rwlock_unlock(&D->tag_reports_lock);
      break;
    case PINBA_TABLE_TAG2_INFO:
      pthread_rwlock_rdlock(&D->tag_reports_lock);
      ret = tag2_info_fetch_row(buf);
      pthread_rwlock_unlock(&D->tag_reports_lock);
      break;
    case PINBA_TABLE_TAG_REPORT:
      pthread_rwlock_rdlock(&D->tag_reports_lock);
      if (by_key) {
        pinba_tag_report *report;

        report = pinba_get_tag_report(share);
        if (!report) {
          DBUG_RETURN(HA_ERR_END_OF_FILE);
        }

        ret = tag_report_fetch_row_by_script(buf, this_index[active_index].str.val,
                                             this_index[active_index].str.len);
        if (ret) {
          free(this_index[active_index].str.val);
          this_index[active_index].str.val = nullptr;
        }
      } else {
        ret = tag_report_fetch_row(buf);
      }
      pthread_rwlock_unlock(&D->tag_reports_lock);
      break;
    case PINBA_TABLE_TAG2_REPORT:
      pthread_rwlock_rdlock(&D->tag_reports_lock);
      if (by_key) {
        pinba_tag_report *report;

        report = pinba_get_tag_report(share);
        if (!report) {
          DBUG_RETURN(HA_ERR_END_OF_FILE);
        }

        ret = tag2_report_fetch_row_by_script(buf, this_index[active_index].str.val,
                                              this_index[active_index].str.len);
        if (ret) {
          free(this_index[active_index].str.val);
          this_index[active_index].str.val = nullptr;
        }
      } else {
        ret = tag2_report_fetch_row(buf);
      }
      pthread_rwlock_unlock(&D->tag_reports_lock);
      break;
    case PINBA_TABLE_TAG_REPORT2:
      pthread_rwlock_rdlock(&D->tag_reports_lock);
      if (by_key) {
        pinba_tag_report *report;

        report = pinba_get_tag_report(share);
        if (!report) {
          DBUG_RETURN(HA_ERR_END_OF_FILE);
        }

        ret = tag_report2_fetch_row_by_script(buf, this_index[active_index].str.val,
                                              this_index[active_index].str.len);
        if (ret) {
          free(this_index[active_index].str.val);
          this_index[active_index].str.val = nullptr;
        }
      } else {
        ret = tag_report2_fetch_row(buf);
      }
      pthread_rwlock_unlock(&D->tag_reports_lock);
      break;
    case PINBA_TABLE_TAG2_REPORT2:
      pthread_rwlock_rdlock(&D->tag_reports_lock);
      if (by_key) {
        pinba_tag_report *report;

        report = pinba_get_tag_report(share);
        if (!report) {
          DBUG_RETURN(HA_ERR_END_OF_FILE);
        }

        ret = tag2_report2_fetch_row_by_script(buf, this_index[active_index].str.val,
                                               this_index[active_index].str.len);
        if (ret) {
          free(this_index[active_index].str.val);
          this_index[active_index].str.val = nullptr;
        }
      } else {
        ret = tag2_report2_fetch_row(buf);
      }
      pthread_rwlock_unlock(&D->tag_reports_lock);
      break;
    case PINBA_TABLE_TAGN_INFO:
      pthread_rwlock_rdlock(&D->tag_reports_lock);
      ret = tagN_info_fetch_row(buf);
      pthread_rwlock_unlock(&D->tag_reports_lock);
      break;
    case PINBA_TABLE_TAGN_REPORT:
      pthread_rwlock_rdlock(&D->tag_reports_lock);
      if (by_key) {
        pinba_tag_report *report;

        report = pinba_get_tag_report(share);
        if (!report) {
          DBUG_RETURN(HA_ERR_END_OF_FILE);
        }

        ret = tagN_report_fetch_row_by_script(buf, this_index[active_index].str.val,
                                              this_index[active_index].str.len);
        if (ret) {
          free(this_index[active_index].str.val);
          this_index[active_index].str.val = nullptr;
        }
      } else {
        ret = tagN_report_fetch_row(buf);
      }
      pthread_rwlock_unlock(&D->tag_reports_lock);
      break;
    case PINBA_TABLE_TAGN_REPORT2:
      pthread_rwlock_rdlock(&D->tag_reports_lock);
      if (by_key) {
        pinba_tag_report *report;

        report = pinba_get_tag_report(share);
        if (!report) {
          DBUG_RETURN(HA_ERR_END_OF_FILE);
        }

        ret = tagN_report2_fetch_row_by_script(buf, this_index[active_index].str.val,
                                               this_index[active_index].str.len);
        if (ret) {
          free(this_index[active_index].str.val);
          this_index[active_index].str.val = nullptr;
        }
      } else {
        ret = tagN_report2_fetch_row(buf);
      }
      pthread_rwlock_unlock(&D->tag_reports_lock);
      break;
    case PINBA_TABLE_RTAG_INFO:
      pthread_rwlock_rdlock(&D->rtag_reports_lock);
      ret = rtag_info_fetch_row(buf);
      pthread_rwlock_unlock(&D->rtag_reports_lock);
      break;
    case PINBA_TABLE_RTAG2_INFO:
      pthread_rwlock_rdlock(&D->rtag_reports_lock);
      ret = rtag2_info_fetch_row(buf);
      pthread_rwlock_unlock(&D->rtag_reports_lock);
      break;
    case PINBA_TABLE_RTAGN_INFO:
      pthread_rwlock_rdlock(&D->rtag_reports_lock);
      ret = rtagN_info_fetch_row(buf);
      pthread_rwlock_unlock(&D->rtag_reports_lock);
      break;
    case PINBA_TABLE_RTAG_REPORT:
      pthread_rwlock_rdlock(&D->rtag_reports_lock);
      if (by_key) {
        pinba_rtag_report *report;

        report = pinba_get_rtag_report(share);
        if (!report) {
          DBUG_RETURN(HA_ERR_END_OF_FILE);
        }

        ret = rtag_report_fetch_row_by_host(buf, this_index[active_index].str.val,
                                            this_index[active_index].str.len);
        if (ret) {
          free(this_index[active_index].str.val);
          this_index[active_index].str.val = nullptr;
        }
      } else {
        ret = rtag_report_fetch_row(buf);
      }
      pthread_rwlock_unlock(&D->rtag_reports_lock);
      break;
    case PINBA_TABLE_RTAG2_REPORT:
      pthread_rwlock_rdlock(&D->rtag_reports_lock);
      if (by_key) {
        pinba_rtag_report *report;

        report = pinba_get_rtag_report(share);
        if (!report) {
          DBUG_RETURN(HA_ERR_END_OF_FILE);
        }

        ret = rtag2_report_fetch_row_by_host(buf, this_index[active_index].str.val,
                                             this_index[active_index].str.len);
        if (ret) {
          free(this_index[active_index].str.val);
          this_index[active_index].str.val = nullptr;
        }
      } else {
        ret = rtag2_report_fetch_row(buf);
      }
      pthread_rwlock_unlock(&D->rtag_reports_lock);
      break;
    case PINBA_TABLE_RTAGN_REPORT:
      pthread_rwlock_rdlock(&D->rtag_reports_lock);
      if (by_key) {
        pinba_rtag_report *report;

        report = pinba_get_rtag_report(share);
        if (!report) {
          DBUG_RETURN(HA_ERR_END_OF_FILE);
        }

        ret = rtagN_report_fetch_row_by_host(buf, this_index[active_index].str.val,
                                             this_index[active_index].str.len);
        if (ret) {
          free(this_index[active_index].str.val);
          this_index[active_index].str.val = nullptr;
        }
      } else {
        ret = rtagN_report_fetch_row(buf);
      }
      pthread_rwlock_unlock(&D->rtag_reports_lock);
      break;
    default:
      /* unsupported table type */
      ret = HA_ERR_INTERNAL_ERROR;
      goto failure;
  }

  if (ret == HA_ERR_KEY_NOT_FOUND) {
    ret = HA_ERR_END_OF_FILE;
  }

failure:
  if (ret) {
    PINBA_SET_NO_ROW(table);
  } else {
    PINBA_SET_FOUND_ROW(table);
  }
  DBUG_RETURN(ret);
}
/* }}} */

/* <fetchers> {{{ */

inline int ha_pinba::requests_fetch_row(unsigned char *, size_t index, size_t *new_index,
                                        int exact) /* {{{ */
{
  Field **field;
  pinba_pool *p = &D->request_pool;
  pinba_saved_column_map_t old_map;
  pinba_stats_record record;

  DBUG_ENTER("ha_pinba::requests_fetch_row");

  pthread_rwlock_rdlock(&D->collector_lock);

  if (index == (size_t)-1) {
    index = p->out;
  }

retry_again:

  if (!exact && index == p->size) {
    index = 0;
  }

  if (new_index) {
    *new_index = index;
  }

  if (index == p->in || index >= (unsigned int)p->size) {
    pthread_rwlock_unlock(&D->collector_lock);
    DBUG_RETURN(HA_ERR_KEY_NOT_FOUND);
  }

  record = REQ_POOL(p)[index];

  if (record.time.tv_sec == 0) { /* invalid record */
    if (exact) {
      pthread_rwlock_unlock(&D->collector_lock);
      DBUG_RETURN(HA_ERR_KEY_NOT_FOUND);
    } else {
      index++;
      goto retry_again;
    }
  }

  current_row_position = index;
  old_map = PINBA_TMP_USE_ALL_COLUMNS(table, table->write_set);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* index */
          (*field)->set_notnull();
          (*field)->store((long)index);
          break;
        case 1: /* hostname */
          (*field)->set_notnull();
          (*field)->store(record.data.hostname, strlen(record.data.hostname), &my_charset_bin);
          break;
        case 2: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)record.data.req_count);
          break;
        case 3: /* server_name */
          (*field)->set_notnull();
          (*field)->store(record.data.server_name, strlen(record.data.server_name),
                          &my_charset_bin);
          break;
        case 4: /* script_name */
          (*field)->set_notnull();
          (*field)->store(record.data.script_name, strlen(record.data.script_name),
                          &my_charset_bin);
          break;
        case 5: /* doc_size */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)(record.data.doc_size), 1000));
          break;
        case 6: /* mem_peak_usage */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)(record.data.mem_peak_usage), 1000));
          break;
        case 7: /* req_time */
          (*field)->set_notnull();
          (*field)->store(pinba_round(timeval_to_float(record.data.req_time), 1000));
          break;
        case 8: /* ru_utime */
          (*field)->set_notnull();
          (*field)->store(pinba_round(timeval_to_float(record.data.ru_utime), 10000));
          break;
        case 9: /* ru_stime */
          (*field)->set_notnull();
          (*field)->store(pinba_round(timeval_to_float(record.data.ru_stime), 10000));
          break;
        case 10: /* timers_cnt */
          (*field)->set_notnull();
          (*field)->store((long)record.timers_cnt);
          break;
        case 11: /* status */
          (*field)->set_notnull();
          (*field)->store((long)record.data.status);
          break;
        case 12: /* memory_footprint */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)record.data.memory_footprint, 1000));
          break;
        case 13: /* schema */
          if (record.data.schema_len) {
            (*field)->set_notnull();
            (*field)->store(record.data.schema, strlen(record.data.schema), &my_charset_bin);
          }
          break;
        case 14: /* tags_cnt */
          (*field)->set_notnull();
          (*field)->store((long)record.data.tags_cnt);
          break;
        case 15: /* tags */
        {
          if (record.data.tags_cnt) {
            char *tags;
            int tags_len;

            if (pinba_tags_to_string(record.data.tag_names, record.data.tag_values,
                                     record.data.tags_cnt, &tags, &tags_len)) {
              (*field)->set_notnull();
              (*field)->store(tags, tags_len, &my_charset_bin);
              free(tags);
              break;
            }
          }

          (*field)->set_notnull();
          (*field)->store("", 0, &my_charset_bin);
        } break;
        case 16: /* timestamp */
          (*field)->set_notnull();
          (*field)->store(record.time.tv_sec);
          break;
        case 17: /* snapshot sequence */
          if (D->snapshot_instance[0]) {
            (*field)->set_notnull();
            (*field)->store(static_cast<longlong>(record.counter), true);
          } else {
            (*field)->set_null();
          }
          break;
        case 18: /* collector instance */
          if (D->snapshot_instance[0]) {
            (*field)->set_notnull();
            (*field)->store(D->snapshot_instance, 32, &my_charset_bin);
          } else {
            (*field)->set_null();
          }
          break;
        default:
          (*field)->set_null();
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);

  if (new_index) {
    *new_index = index + 1;
  }
  pthread_rwlock_unlock(&D->collector_lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::timers_fetch_row(unsigned char *, size_t index, size_t *new_index,
                                      int exact) /* {{{ */
{
  Field **field;
  pinba_saved_column_map_t old_map;
  pinba_pool *p = &D->request_pool;
  pinba_pool *timer_pool = &D->timer_pool;
  pinba_timer_record *timer;
  pinba_stats_record record;
  const uint index_slot = active_index < PINBA_MAX_KEYS ? active_index : 0;

  DBUG_ENTER("ha_pinba::timers_fetch_row");

  pthread_rwlock_rdlock(&D->collector_lock);

  if (index == (size_t)-1) {
    index = timer_pool->out;
  }

  if (new_index) {
    *new_index = index;
  }

try_next:

  if (!exact && index == timer_pool->size) {
    index = 0;
  }

  if (index == timer_pool->in || index >= (unsigned int)timer_pool->size) {
    pthread_rwlock_unlock(&D->collector_lock);
    DBUG_RETURN(HA_ERR_KEY_NOT_FOUND);
  }

  timer = TIMER_POOL(timer_pool) + index;

  if (REQ_POOL(p)[timer->request_id].time.tv_sec == 0) {
    if (exact) {
      pthread_rwlock_unlock(&D->collector_lock);
      DBUG_RETURN(HA_ERR_KEY_NOT_FOUND);
    }
    index++;
    this_index[index_slot].position = 0;
    goto try_next;
  }

  record = REQ_POOL(p)[timer->request_id];
  if (!exact && this_index[index_slot].position >= record.timers_cnt) {
    this_index[index_slot].position = 0;
    goto try_next;
  }
  if (!exact || new_index) {
    this_index[index_slot].position++;
  }

  current_row_position = index;
  old_map = PINBA_TMP_USE_ALL_COLUMNS(table, table->write_set);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* index */
          (*field)->set_notnull();
          (*field)->store((long)index);
          break;
        case 1: /* request_id */
          (*field)->set_notnull();
          (*field)->store((long)timer->request_id);
          break;
        case 2: /* hit_count */
          (*field)->set_notnull();
          (*field)->store(timer->hit_count);
          break;
        case 3: /* value */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(timer->value));
          break;
        default:
          (*field)->set_null();
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);

  if (new_index) {
    *new_index = index + 1;
  }
  pthread_rwlock_unlock(&D->collector_lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::timers_fetch_row_by_request_id(unsigned char *, size_t index,
                                                    size_t *new_index) /* {{{ */
{
  Field **field;
  pinba_saved_column_map_t old_map;
  pinba_pool *p = &D->request_pool;
  pinba_timer_record *timer;
  pinba_stats_record *record;

  DBUG_ENTER("ha_pinba::timers_fetch_row_by_request_id");

  pthread_rwlock_rdlock(&D->collector_lock);

  if (new_index) {
    *new_index = index;
  }

  if (index == p->in || index >= (unsigned int)D->settings.request_pool_size || p->in == p->out) {
    pthread_rwlock_unlock(&D->collector_lock);
    DBUG_RETURN(HA_ERR_KEY_NOT_FOUND);
  }

  record = REQ_POOL(p) + index;

  if (record->active == 0 || this_index[active_index].position >= record->timers_cnt) {
    pthread_rwlock_unlock(&D->collector_lock);
    DBUG_RETURN(HA_ERR_END_OF_FILE);
  }

  timer = record_get_timer(&D->timer_pool, record, this_index[active_index].position);
  current_row_position =
      record_get_timer_id(&D->timer_pool, record, this_index[active_index].position);
  old_map = PINBA_TMP_USE_ALL_COLUMNS(table, table->write_set);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* index */
          (*field)->set_notnull();
          (*field)->store(
              (long)record_get_timer_id(&D->timer_pool, record, this_index[active_index].position));
          break;
        case 1: /* request_id */
          (*field)->set_notnull();
          (*field)->store((long)index);
          break;
        case 2: /* hit_count */
          (*field)->set_notnull();
          (*field)->store(timer->hit_count);
          break;
        case 3: /* value */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(timer->value));
          break;
        default:
          (*field)->set_null();
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);

  /* XXX this smells funny */
  if (new_index && (size_t)this_index[active_index].position == (size_t)(record->timers_cnt - 1)) {
    *new_index = index + 1;
    this_index[active_index].position = -1;
  }
  pthread_rwlock_unlock(&D->collector_lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::tags_fetch_row(unsigned char *, size_t index, size_t *new_index,
                                    bool exact) /* {{{ */
{
  Field **field;
  pinba_saved_column_map_t old_map;
  pinba_tag *tag;

  DBUG_ENTER("ha_pinba::tags_fetch_row");

  pthread_rwlock_rdlock(&D->collector_lock);

  if (new_index) {
    *new_index = index;
  }

  tag = pinba_tag_get_after(index, exact);
  if (!tag) {
    pthread_rwlock_unlock(&D->collector_lock);
    DBUG_RETURN(exact ? HA_ERR_KEY_NOT_FOUND : HA_ERR_END_OF_FILE);
  }
  index = tag->id;
  current_row_position = index;
  pin_tag_cursor(tag);

  old_map = PINBA_TMP_USE_ALL_COLUMNS(table, table->write_set);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* id */
          (*field)->set_notnull();
          (*field)->store((long)index);
          break;
        case 1: /* name */
          (*field)->set_notnull();
          (*field)->store(tag->name, tag->name_len, &my_charset_bin);
          break;
        default:
          (*field)->set_null();
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);

  if (new_index) {
    *new_index = index + 1;
  }
  pthread_rwlock_unlock(&D->collector_lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::tags_fetch_row_by_name(unsigned char *, char *name) /* {{{ */
{
  Field **field;
  pinba_saved_column_map_t old_map;
  pinba_tag *tag;

  DBUG_ENTER("ha_pinba::tags_fetch_row_by_name");

  pthread_rwlock_rdlock(&D->collector_lock);

  tag = pinba_tag_get_by_name(name);
  if (!tag) {
    pthread_rwlock_unlock(&D->collector_lock);
    DBUG_RETURN(HA_ERR_KEY_NOT_FOUND);
  }
  current_row_position = tag->id;
  pin_tag_cursor(tag);

  old_map = PINBA_TMP_USE_ALL_COLUMNS(table, table->write_set);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* id */
          (*field)->set_notnull();
          (*field)->store((long)tag->id);
          break;
        case 1: /* name */
          (*field)->set_notnull();
          (*field)->store(tag->name, tag->name_len, &my_charset_bin);
          break;
        default:
          (*field)->set_null();
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);

  pthread_rwlock_unlock(&D->collector_lock);
  DBUG_RETURN(0);
}
/* }}} */

// Caller holds collector_lock, so each returned row belongs to one live request.
static void pinba_store_timer_snapshot_field(Field *field, uint column, pinba_timer_record *timer,
                                             pinba_stats_record *record, size_t position) {
  if (!D->snapshot_instance[0] || !record->active) {
    field->set_null();
    return;
  }
  switch (column) {
    case 3:
      field->set_notnull();
      field->store(static_cast<longlong>(timer->request_id), true);
      break;
    case 4:
      field->set_notnull();
      field->store(static_cast<longlong>(record->counter), true);
      break;
    case 5:
      field->set_notnull();
      field->store(record->data.server_name, record->data.server_name_len, &my_charset_bin);
      break;
    case 6:
      field->set_notnull();
      field->store(record->data.hostname, record->data.hostname_len, &my_charset_bin);
      break;
    case 7:
      field->set_notnull();
      field->store(record->time.tv_sec);
      break;
    case 8:
      field->set_notnull();
      field->store(timeval_to_float(timer->value));
      break;
    case 9:
      field->set_notnull();
      field->store(timer->hit_count);
      break;
    case 10: {
      pinba_tag *tag = pinba_tag_get_by_id(timer->tag_ids[position]);
      if (tag != nullptr) {
        field->set_notnull();
        field->store(tag->name, tag->name_len, &my_charset_bin);
      } else {
        field->set_null();
      }
      break;
    }
    case 11:
      field->set_notnull();
      field->store(D->snapshot_instance, 32, &my_charset_bin);
      break;
    case 12:
      field->set_notnull();
      field->store(timeval_to_float(timer->ru_utime));
      break;
    case 13:
      field->set_notnull();
      field->store(timeval_to_float(timer->ru_stime));
      break;
    case 14:
      field->set_notnull();
      field->store(timer->tag_num);
      break;
    default:
      field->set_null();
      break;
  }
}

inline int ha_pinba::tag_values_fetch_next(unsigned char *, size_t *index,
                                           size_t *position) /* {{{ */
{
  Field **field;
  pinba_saved_column_map_t old_map;
  pinba_pool *timer_pool = &D->timer_pool;
  pinba_timer_record *timer;

  DBUG_ENTER("ha_pinba::tag_values_fetch_row");

  pthread_rwlock_rdlock(&D->collector_lock);

retry_next:

  if (*index == (size_t)-1) {
    *index = timer_pool->out;
  }

  if (*position == (size_t)-1) {
    (*position) = 0;
  }

  if (*index == timer_pool->size) {
    *index = 0;
  }

  if (*index == timer_pool->in || *index >= (unsigned int)timer_pool->size ||
      timer_pool->in == timer_pool->out) {
    pthread_rwlock_unlock(&D->collector_lock);
    DBUG_RETURN(HA_ERR_KEY_NOT_FOUND);
  }

  timer = TIMER_POOL(timer_pool) + *index;

  if ((*position) >= timer->tag_num) {
    (*position) = 0;
    (*index)++;
    goto retry_next;
  }

  old_map = PINBA_TMP_USE_ALL_COLUMNS(table, table->write_set);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* timer_id */
          (*field)->set_notnull();
          (*field)->store((long)*index);
          break;
        case 1: /* tad_id */
          (*field)->set_notnull();
          (*field)->store((long)timer->tag_ids[*position]);
          break;
        case 2: /* name */
          (*field)->set_notnull();
          (*field)->store(timer->tag_values[*position]->str, timer->tag_values[*position]->len,
                          &my_charset_bin);
          break;
        default:
          if (timer->request_id < D->request_pool.size) {
            pinba_store_timer_snapshot_field(*field, PINBA_FIELD_INDEX(*field), timer,
                                             REQ_POOL(&D->request_pool) + timer->request_id,
                                             *position);
          } else {
            (*field)->set_null();
          }
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);

  pthread_rwlock_unlock(&D->collector_lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::tag_values_fetch_by_timer_id(unsigned char *) /* {{{ */
{
  Field **field;
  pinba_saved_column_map_t old_map;
  pinba_pool *timer_pool = &D->timer_pool;
  pinba_pool *p = &D->request_pool;
  pinba_timer_record *timer;
  pinba_stats_record *record;

  DBUG_ENTER("ha_pinba::tag_values_fetch_by_timer_id");

  pthread_rwlock_rdlock(&D->collector_lock);

  if (this_index[0].ival == timer_pool->in ||
      this_index[0].ival >= (unsigned int)timer_pool->size || timer_pool->in == timer_pool->out) {
    pthread_rwlock_unlock(&D->collector_lock);
    DBUG_RETURN(HA_ERR_KEY_NOT_FOUND);
  }

  timer = TIMER_POOL(timer_pool) + this_index[0].ival;

  if (timer->tag_num == 0) {
    pthread_rwlock_unlock(&D->collector_lock);
    DBUG_RETURN(HA_ERR_KEY_NOT_FOUND);
  }

  record = REQ_POOL(p) + timer->request_id;

  if (record->active == 0) {
    pthread_rwlock_unlock(&D->collector_lock);
    DBUG_RETURN(HA_ERR_KEY_NOT_FOUND);
  }

  old_map = PINBA_TMP_USE_ALL_COLUMNS(table, table->write_set);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* timer_id */
          (*field)->set_notnull();
          (*field)->store((long)this_index[0].ival);
          break;
        case 1: /* tag_id */
          (*field)->set_notnull();
          (*field)->store((long)timer->tag_ids[this_index[0].position]);
          break;
        case 2: /* name */
          (*field)->set_notnull();
          (*field)->store(timer->tag_values[this_index[0].position]->str,
                          timer->tag_values[this_index[0].position]->len, &my_charset_bin);
          break;
        default:
          pinba_store_timer_snapshot_field(*field, PINBA_FIELD_INDEX(*field), timer, record,
                                           this_index[0].position);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);

  pthread_rwlock_unlock(&D->collector_lock);
  DBUG_RETURN(0);
}
/* }}} */

#define REPORT_PERCENTILE_FIELD(last_field_num, data, cnt)                               \
  if (PINBA_FIELD_INDEX(*field) > (last_field_num) &&                                    \
      PINBA_FIELD_INDEX(*field) <= (last_field_num) + share->percentiles_num) {          \
    int p_num = PINBA_FIELD_INDEX(*field) - (last_field_num) - 1;                        \
    (*field)->set_notnull();                                                             \
    (*field)->store(                                                                     \
        pinba_histogram_value((pinba_std_report *)report, data,                          \
                              pinba_percentile_rank((cnt), share->percentiles[p_num]))); \
  } else {                                                                               \
    (*field)->set_null();                                                                \
  }

#define REPORT_FETCH_TOP_BLOCK(report_num)                                                    \
  Field **field;                                                                              \
  pinba_saved_column_map_t old_map;                                                           \
  struct pinba_report##report_num##_data *data;                                               \
  char index[PINBA_MAX_LINE_LEN] = {0};                                                       \
  pinba_report *report;                                                                       \
                                                                                              \
  DBUG_ENTER("ha_pinba::report ##report_num## _fetch_row");                                   \
                                                                                              \
  report = pinba_get_report(share);                                                           \
  if (!report) {                                                                              \
    DBUG_RETURN(HA_ERR_END_OF_FILE);                                                          \
  }                                                                                           \
                                                                                              \
  pthread_rwlock_rdlock(&report->std.lock);                                                   \
  if (this_index[0].position == 0 || this_index[0].str.val == nullptr) {                      \
    data = (struct pinba_report##report_num##_data *)pinba_map_first(report->results, index); \
  } else {                                                                                    \
    snprintf(index, sizeof(index), "%s", this_index[0].str.val);                              \
    data = (struct pinba_report##report_num##_data *)pinba_map_next(report->results, index);  \
    free(this_index[0].str.val);                                                              \
    this_index[0].str.val = nullptr;                                                          \
  }                                                                                           \
                                                                                              \
  if (UNLIKELY(!data)) {                                                                      \
    pthread_rwlock_unlock(&report->std.lock);                                                 \
    DBUG_RETURN(HA_ERR_END_OF_FILE);                                                          \
  }                                                                                           \
                                                                                              \
  this_index[0].str.val = strdup(index);                                                      \
  this_index[0].position++;                                                                   \
                                                                                              \
  old_map = PINBA_TMP_USE_ALL_COLUMNS(table, table->write_set);

inline int ha_pinba::report1_fetch_row(unsigned char *) /* {{{ */
{
  REPORT_FETCH_TOP_BLOCK(1);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 1: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 2: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 3: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          timeval_to_float(report->time_total));
          break;
        case 4: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 5: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 6: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 7: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 8: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 9: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 10: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 11: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 12: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
          break;
        case 13: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 14: /* script_name */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen(index), &my_charset_bin);
          break;
        case 15: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 16: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 17: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 18: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(18, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::report2_fetch_row(unsigned char *) /* {{{ */
{
  REPORT_FETCH_TOP_BLOCK(2);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 1: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 2: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 3: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          (float)timeval_to_float(report->time_total));
          break;
        case 4: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 5: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 6: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 7: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 8: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 9: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 10: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 11: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 12: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / (float)report->kbytes_total);
          break;
        case 13: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 14: /* server_name */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen(index), &my_charset_bin);
          break;
        case 15: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 16: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 17: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 18: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(18, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::report3_fetch_row(unsigned char *) /* {{{ */
{
  REPORT_FETCH_TOP_BLOCK(3);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 1: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 2: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 3: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          (float)timeval_to_float(report->time_total));
          break;
        case 4: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 5: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 6: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 7: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 8: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 9: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 10: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 11: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 12: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / (float)report->kbytes_total);
          break;
        case 13: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 14: /* hostname */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen(index), &my_charset_bin);
          break;
        case 15: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 16: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 17: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 18: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(18, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::report4_fetch_row(unsigned char *) /* {{{ */
{
  REPORT_FETCH_TOP_BLOCK(4);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 1: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 2: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 3: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          (float)timeval_to_float(report->time_total));
          break;
        case 4: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 5: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 6: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 7: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 8: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 9: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 10: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 11: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 12: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
          break;
        case 13: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 14: /* server_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->server_name, strlen((const char *)data->server_name),
                          &my_charset_bin);
          break;
        case 15: /* script_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->script_name, strlen((const char *)data->script_name),
                          &my_charset_bin);
          break;
        case 16: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 17: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 18: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 19: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(19, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::report5_fetch_row(unsigned char *) /* {{{ */
{
  REPORT_FETCH_TOP_BLOCK(5);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 1: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 2: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 3: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          timeval_to_float(report->time_total));
          break;
        case 4: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 5: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 6: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 7: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 8: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 9: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 10: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 11: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 12: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
          break;
        case 13: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 14: /* hostname */
          (*field)->set_notnull();
          (*field)->store((const char *)data->hostname, strlen((const char *)data->hostname),
                          &my_charset_bin);
          break;
        case 15: /* script_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->script_name, strlen((const char *)data->script_name),
                          &my_charset_bin);
          break;
        case 16: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 17: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 18: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 19: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(19, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::report6_fetch_row(unsigned char *) /* {{{ */
{
  REPORT_FETCH_TOP_BLOCK(6);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 1: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 2: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 3: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          timeval_to_float(report->time_total));
          break;
        case 4: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 5: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 6: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 7: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 8: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 9: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 10: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 11: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 12: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
          break;
        case 13: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 14: /* hostname */
          (*field)->set_notnull();
          (*field)->store((const char *)data->hostname, strlen((const char *)data->hostname),
                          &my_charset_bin);
          break;
        case 15: /* server_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->server_name, strlen((const char *)data->server_name),
                          &my_charset_bin);
          break;
        case 16: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 17: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 18: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 19: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(19, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::report7_fetch_row(unsigned char *) /* {{{ */
{
  REPORT_FETCH_TOP_BLOCK(7);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 1: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 2: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 3: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          timeval_to_float(report->time_total));
          break;
        case 4: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 5: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 6: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 7: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 8: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 9: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 10: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 11: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 12: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
          break;
        case 13: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 14: /* hostname */
          (*field)->set_notnull();
          (*field)->store((const char *)data->hostname, strlen((const char *)data->hostname),
                          &my_charset_bin);
          break;
        case 15: /* server_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->server_name, strlen((const char *)data->server_name),
                          &my_charset_bin);
          break;
        case 16: /* script_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->script_name, strlen((const char *)data->script_name),
                          &my_charset_bin);
          break;
        case 17: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 18: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 19: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 20: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(20, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::report8_fetch_row(unsigned char *) /* {{{ */
{
  REPORT_FETCH_TOP_BLOCK(8);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 1: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 2: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 3: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          timeval_to_float(report->time_total));
          break;
        case 4: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 5: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 6: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 7: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 8: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 9: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 10: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 11: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 12: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
          break;
        case 13: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 14: /* status */
          (*field)->set_notnull();
          (*field)->store((long)data->status);
          break;
        case 15: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 16: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 17: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 18: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(18, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::report9_fetch_row(unsigned char *) /* {{{ */
{
  REPORT_FETCH_TOP_BLOCK(9);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 1: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 2: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 3: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          timeval_to_float(report->time_total));
          break;
        case 4: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 5: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 6: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 7: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 8: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 9: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 10: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 11: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 12: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
          break;
        case 13: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 14: /* script_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->script_name, strlen((const char *)data->script_name),
                          &my_charset_bin);
          break;
        case 15: /* status */
          (*field)->set_notnull();
          (*field)->store((long)data->status);
          break;
        case 16: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 17: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 18: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 19: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(19, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::report10_fetch_row(unsigned char *) /* {{{ */
{
  REPORT_FETCH_TOP_BLOCK(10);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 1: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 2: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 3: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          timeval_to_float(report->time_total));
          break;
        case 4: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 5: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 6: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 7: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 8: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 9: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 10: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 11: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 12: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
          break;
        case 13: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 14: /* server_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->server_name, strlen((const char *)data->server_name),
                          &my_charset_bin);
          break;
        case 15: /* status */
          (*field)->set_notnull();
          (*field)->store((long)data->status);
          break;
        case 16: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 17: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 18: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 19: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(19, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::report11_fetch_row(unsigned char *) /* {{{ */
{
  REPORT_FETCH_TOP_BLOCK(11);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 1: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 2: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 3: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          timeval_to_float(report->time_total));
          break;
        case 4: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 5: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 6: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 7: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 8: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 9: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 10: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 11: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 12: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
          break;
        case 13: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 14: /* hostname */
          (*field)->set_notnull();
          (*field)->store((const char *)data->hostname, strlen((const char *)data->hostname),
                          &my_charset_bin);
          break;
        case 15: /* status */
          (*field)->set_notnull();
          (*field)->store((long)data->status);
          break;
        case 16: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 17: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 18: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 19: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(19, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::report12_fetch_row(unsigned char *) /* {{{ */
{
  REPORT_FETCH_TOP_BLOCK(12);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 1: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 2: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 3: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          timeval_to_float(report->time_total));
          break;
        case 4: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 5: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 6: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 7: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 8: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 9: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 10: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 11: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 12: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
          break;
        case 13: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 14: /* script_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->hostname, strlen((const char *)data->hostname),
                          &my_charset_bin);
          break;
        case 15: /* script_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->script_name, strlen((const char *)data->script_name),
                          &my_charset_bin);
          break;
        case 16: /* status */
          (*field)->set_notnull();
          (*field)->store((long)data->status);
          break;
        case 17: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 18: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 19: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 20: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(20, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::report13_fetch_row(unsigned char *) /* {{{ */
{
  REPORT_FETCH_TOP_BLOCK(13);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 1: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 2: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 3: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          timeval_to_float(report->time_total));
          break;
        case 4: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 5: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 6: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 7: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 8: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 9: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 10: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 11: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 12: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
          break;
        case 13: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 14: /* schema */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen(index), &my_charset_bin);
          break;
        case 15: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 16: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 17: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 18: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(18, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::report14_fetch_row(unsigned char *) /* {{{ */
{
  REPORT_FETCH_TOP_BLOCK(14);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 1: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 2: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 3: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          timeval_to_float(report->time_total));
          break;
        case 4: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 5: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 6: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 7: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 8: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 9: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 10: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 11: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 12: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
          break;
        case 13: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 14: /* script_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->script_name, strlen((const char *)data->script_name),
                          &my_charset_bin);
          break;
        case 15: /* schema */
          (*field)->set_notnull();
          (*field)->store(data->schema, strlen(data->schema), &my_charset_bin);
          break;
        case 16: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 17: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 18: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 19: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(19, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::report15_fetch_row(unsigned char *) /* {{{ */
{
  REPORT_FETCH_TOP_BLOCK(15);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 1: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 2: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 3: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          timeval_to_float(report->time_total));
          break;
        case 4: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 5: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 6: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 7: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 8: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 9: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 10: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 11: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 12: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
          break;
        case 13: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 14: /* server_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->server_name, strlen((const char *)data->server_name),
                          &my_charset_bin);
          break;
        case 15: /* schema */
          (*field)->set_notnull();
          (*field)->store(data->schema, strlen(data->schema), &my_charset_bin);
          break;
        case 16: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 17: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 18: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 19: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(19, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::report16_fetch_row(unsigned char *) /* {{{ */
{
  REPORT_FETCH_TOP_BLOCK(16);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 1: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 2: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 3: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          timeval_to_float(report->time_total));
          break;
        case 4: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 5: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 6: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 7: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 8: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 9: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 10: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 11: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 12: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
          break;
        case 13: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 14: /* hostname */
          (*field)->set_notnull();
          (*field)->store((const char *)data->hostname, strlen((const char *)data->hostname),
                          &my_charset_bin);
          break;
        case 15: /* schema */
          (*field)->set_notnull();
          (*field)->store(data->schema, strlen(data->schema), &my_charset_bin);
          break;
        case 16: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 17: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 18: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 19: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(19, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::report17_fetch_row(unsigned char *) /* {{{ */
{
  REPORT_FETCH_TOP_BLOCK(17);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 1: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 2: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 3: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          timeval_to_float(report->time_total));
          break;
        case 4: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 5: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 6: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 7: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 8: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 9: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 10: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 11: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 12: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
          break;
        case 13: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 14: /* hostname */
          (*field)->set_notnull();
          (*field)->store((const char *)data->hostname, strlen((const char *)data->hostname),
                          &my_charset_bin);
          break;
        case 15: /* script_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->script_name, strlen((const char *)data->script_name),
                          &my_charset_bin);
          break;
        case 16: /* schema */
          (*field)->set_notnull();
          (*field)->store(data->schema, strlen(data->schema), &my_charset_bin);
          break;
        case 17: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 18: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 19: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 20: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(20, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::report18_fetch_row(unsigned char *) /* {{{ */
{
  REPORT_FETCH_TOP_BLOCK(18);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 1: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 2: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 3: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          timeval_to_float(report->time_total));
          break;
        case 4: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 5: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 6: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 7: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 8: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 9: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 10: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 11: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 12: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
          break;
        case 13: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 14: /* hostname */
          (*field)->set_notnull();
          (*field)->store((const char *)data->hostname, strlen((const char *)data->hostname),
                          &my_charset_bin);
          break;
        case 15: /* status */
          (*field)->set_notnull();
          (*field)->store((long)data->status);
          break;
        case 16: /* schema */
          (*field)->set_notnull();
          (*field)->store(data->schema, strlen(data->schema), &my_charset_bin);
          break;
        case 17: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 18: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 19: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 20: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(20, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::info_fetch_row(unsigned char *) /* {{{ */
{
  Field **field;
  pinba_saved_column_map_t old_map;
  pinba_report *report;

  DBUG_ENTER("ha_pinba::info_fetch_row");

  report = pinba_get_report(share);

  if (!report) {
    DBUG_RETURN(HA_ERR_END_OF_FILE);
  }

  pthread_rwlock_rdlock(&report->std.lock);
  if (this_index[0].position == 0) {
    /* report->std.time_interval = pinba_get_time_interval(); */
  } else {
    pthread_rwlock_unlock(&report->std.lock);
    DBUG_RETURN(HA_ERR_END_OF_FILE);
  }

  this_index[0].position++;

  old_map = PINBA_TMP_USE_ALL_COLUMNS(table, table->write_set);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)report->std.results_cnt);
          break;
        case 1: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)timeval_to_float(report->time_total), 1000));
          break;
        case 2: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)timeval_to_float(report->ru_utime_total), 1000));
          break;
        case 3: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)timeval_to_float(report->ru_stime_total), 1000));
          break;
        case 4: /* time_interval */
          (*field)->set_notnull();
          (*field)->store((long)report->std.time_interval);
          break;
        case 5: /* kbytes_total */
          (*field)->set_notnull();
          (*field)->store(pinba_round(report->kbytes_total, 1000));
          break;
        case 6: /* memory_footprint */
          (*field)->set_notnull();
          (*field)->store(pinba_round(report->memory_footprint, 1000));
          break;
        case 7: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value(
              (pinba_std_report *)report, report->std.histogram_data, report->std.results_cnt / 2));
          break;
        default:
          REPORT_PERCENTILE_FIELD(7, report->std.histogram_data, report->std.results_cnt)
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::status_fetch_row(unsigned char *) /* {{{ */
{
  Field **field;
  pinba_saved_column_map_t old_map;

  DBUG_ENTER("ha_pinba::status_fetch_row");

  if (this_index[0].position != 0) {
    DBUG_RETURN(HA_ERR_END_OF_FILE);
  }

  this_index[0].position++;

  old_map = PINBA_TMP_USE_ALL_COLUMNS(table, table->write_set);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* current_temp_pool_size */
          (*field)->set_notnull();
          (*field)->store(static_cast<long>(
              std::min<uint64_t>(pinba_count_get(pinba_metric::staging_slots), INT_MAX)));
          break;
        case 1: /* current_timer_pool_size */
          (*field)->set_notnull();
          pthread_rwlock_rdlock(&D->timer_lock);
          (*field)->store(static_cast<long>(std::min<size_t>(D->timer_pool.size, INT_MAX)));
          pthread_rwlock_unlock(&D->timer_lock);
          break;
        case 2: /* lost_tmp_records */
          (*field)->set_notnull();
          pthread_rwlock_rdlock(&D->stats_lock);
          (*field)->store(static_cast<long>(std::min<size_t>(D->stats.lost_tmp_records, INT_MAX)));
          pthread_rwlock_unlock(&D->stats_lock);
          break;
        case 3: /* invalid_packets */
          (*field)->set_notnull();
          (*field)->store(static_cast<long>(
              std::min<uint64_t>(pinba_count_get(pinba_metric::udp_decode_errors), INT_MAX)));
          break;
        case 4: /* invalid_request_data */
          (*field)->set_notnull();
          pthread_rwlock_rdlock(&D->stats_lock);
          (*field)->store(
              static_cast<long>(std::min<size_t>(D->stats.invalid_request_data, INT_MAX)));
          pthread_rwlock_unlock(&D->stats_lock);
          break;
        case 5: /* build string */
#ifdef PINBA_ENGINE_PINBA_BUILD_STRING
          (*field)->set_notnull();
          (*field)->store((const char *)PINBA_ENGINE_PINBA_BUILD_STRING,
                          strlen((char *)PINBA_ENGINE_PINBA_BUILD_STRING), &my_charset_bin);
#endif
          break;
        case 6: /* dictionary size */
          (*field)->set_notnull();
          pthread_rwlock_rdlock(&D->words_lock);
          (*field)->store(
              static_cast<long>(std::min<size_t>(pinba_map_count(D->dictionary), INT_MAX)));
          pthread_rwlock_unlock(&D->words_lock);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  DBUG_RETURN(0);
}
/* }}} */

inline const char *_pinba_kind_to_str(pinba_report_kind kind) /* {{{ */
{
  switch (kind) {
    case PINBA_BASE_REPORT_KIND:
      return "base";
    case PINBA_TAG_REPORT_KIND:
      return "tag";
    case PINBA_RTAG_REPORT_KIND:
      return "rtag";
  }
  return "unknown";
}
/* }}} */

inline const char *_pinba_type_to_str(pinba_report_type type) /* {{{ */
{
  return type_names[type];
}
/* }}} */

inline void _pinba_flags_to_str(int flags, char *str, size_t str_size) /* {{{ */
{
  const char *names[] = {"conditional", "tagged", "indexed"};
  int len = 0, i;

  for (i = 0; i < 3; i++) {
    if ((flags & (1 << (i + 1))) != 0) {
      if (len == 0) {
        len = snprintf(str, str_size, "%s", names[i]);
      } else {
        len += snprintf(str + len, str_size - (size_t)len, ", %s", names[i]);
      }
    }
  }
}
/* }}} */

inline int ha_pinba::active_reports_fetch_row(unsigned char *) /* {{{ */
{
  Field **field;
  pinba_saved_column_map_t old_map;
  char index[PINBA_MAX_LINE_LEN] = {0};
  char index_sub[PINBA_MAX_LINE_LEN] = {0};
  char *tmp, flags_str[256] = {0};
  pinba_report_tables *tables;
  void *dummy;
  size_t table_type;
  pinba_std_report *std;

  DBUG_ENTER("ha_pinba::active_reports_fetch_row");

  pthread_mutex_lock(&D->share_mutex);
  if (this_index[0].position == 0 || this_index[0].str.val == nullptr) {
    tables = (pinba_report_tables *)pinba_map_first(D->reports_to_tables, index);

    while (tables && !tables->std) {
      /* ignore empty records */
      tables = (pinba_report_tables *)pinba_map_next(D->reports_to_tables, index);
    }

    if (!tables) {
      pthread_mutex_unlock(&D->share_mutex);
      DBUG_RETURN(HA_ERR_END_OF_FILE);
    }

    index_sub[0] = '\0';
    dummy = pinba_map_first(tables->tables, index_sub);

    if (!dummy) {
      pthread_mutex_unlock(&D->share_mutex);
      DBUG_RETURN(HA_ERR_END_OF_FILE);
    }
  } else {
    snprintf(index, sizeof(index), "%s", this_index[0].str.val);
    tables = (pinba_report_tables *)pinba_map_get(D->reports_to_tables, index);

  repeat_with_next_report:

    while (tables && !tables->std) {
      /* ignore empty records */
      tables = (pinba_report_tables *)pinba_map_next(D->reports_to_tables, index);
    }

    if (!tables) {
      free(this_index[0].str.val);
      this_index[0].str.val = nullptr;
      pthread_mutex_unlock(&D->share_mutex);
      DBUG_RETURN(HA_ERR_END_OF_FILE);
    }

    if (this_index[0].subindex.val == nullptr) {
      index_sub[0] = '\0';
      dummy = pinba_map_first(tables->tables, index_sub);
    } else {
      snprintf(index_sub, sizeof(index_sub), "%s", this_index[0].subindex.val);
      dummy = pinba_map_next(tables->tables, index_sub);
      free(this_index[0].subindex.val);
      this_index[0].subindex.val = nullptr;
    }

    if (!dummy) {
      tables = (pinba_report_tables *)pinba_map_next(D->reports_to_tables, index);
      goto repeat_with_next_report;
    }
  }

  table_type = pinba_ptr_to_table_type(dummy);
  if (table_type == PINBA_TABLE_HISTOGRAM_VIEW) {
    /* do not display histograms */
    tables = (pinba_report_tables *)pinba_map_next(D->reports_to_tables, index);
    goto repeat_with_next_report;
  }

  std = tables->std;

  this_index[0].str.val = strdup(index);
  this_index[0].subindex.val = strdup(index_sub);
  this_index[0].position++;

  old_map = PINBA_TMP_USE_ALL_COLUMNS(table, table->write_set);

  pthread_rwlock_rdlock(&std->lock);
  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      (*field)->set_notnull();
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* id */
          (*field)->store(index, strlen(index), &my_charset_bin);
          break;
        case 1: /* name */
          (*field)->store(index_sub, strlen(index_sub), &my_charset_bin);
          break;
        case 2: /* kind */
          tmp = (char *)_pinba_kind_to_str(std->report_kind);
          (*field)->store(tmp, strlen(tmp), &my_charset_bin);
          break;
        case 3: /* type */
          tmp = (char *)_pinba_type_to_str(std->type);
          (*field)->store(tmp, strlen(tmp), &my_charset_bin);
          break;
        case 4: /* results_cnt */
          (*field)->store((long)std->results_cnt);
          break;
        case 5: /* ru_utime_per_packet */
          if (std->packets_cnt > 0) {
            float ru_utime = timeval_to_float(std->ru_utime);
            ru_utime *= 1000000;
            (*field)->store((float)ru_utime / std->packets_cnt);
          } else {
            (*field)->store((long)0);
          }
          break;
        case 6: /* ru_stime_per_packet */
          if (std->packets_cnt > 0) {
            float ru_stime = timeval_to_float(std->ru_stime);
            ru_stime *= 1000000;
            (*field)->store((float)ru_stime / std->packets_cnt);
          } else {
            (*field)->store((long)0);
          }
          break;
        case 7: /* use_cnt */
          (*field)->store((long)std->use_cnt);
          break;
        case 8: /* flags */
          _pinba_flags_to_str(std->flags, flags_str, sizeof(flags_str));
          (*field)->store(flags_str, strlen(flags_str), &my_charset_bin);
          break;
      }
    }
  }
  pthread_rwlock_unlock(&std->lock);
  pthread_mutex_unlock(&D->share_mutex);

  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  DBUG_RETURN(0);
}
/* }}} */

#define TAG_INFO_FETCH_TOP_BLOCK(report_name, kind)                                      \
  Field **field;                                                                         \
  pinba_saved_column_map_t old_map;                                                      \
  struct pinba_##report_name##_data *data = nullptr;                                     \
  pinba_##kind##_report *report;                                                         \
  char index[PINBA_MAX_LINE_LEN] = {0};                                                  \
                                                                                         \
  DBUG_ENTER("ha_pinba:: ##report_name## _fetch_row");                                   \
                                                                                         \
  if (!share->params || share->params[0][0] == '\0') {                                   \
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);                                                  \
  }                                                                                      \
                                                                                         \
  report = pinba_get_##kind##_report(share);                                             \
  if (!report) {                                                                         \
    DBUG_RETURN(HA_ERR_END_OF_FILE);                                                     \
  }                                                                                      \
                                                                                         \
  pthread_rwlock_rdlock(&report->std.lock);                                              \
  if (this_index[0].position == 0) {                                                     \
    data = (struct pinba_##report_name##_data *)pinba_map_first(report->results, index); \
  } else {                                                                               \
    snprintf(index, sizeof(index), "%s", this_index[0].str.val);                         \
    data = (struct pinba_##report_name##_data *)pinba_map_next(report->results, index);  \
    free(this_index[0].str.val);                                                         \
    this_index[0].str.val = nullptr;                                                     \
  }                                                                                      \
                                                                                         \
  if (UNLIKELY(!data)) {                                                                 \
    pthread_rwlock_unlock(&report->std.lock);                                            \
    DBUG_RETURN(HA_ERR_END_OF_FILE);                                                     \
  }                                                                                      \
                                                                                         \
  this_index[0].str.val = strdup(index);                                                 \
  this_index[0].position++;                                                              \
                                                                                         \
  old_map = PINBA_TMP_USE_ALL_COLUMNS(table, table->write_set);

inline int ha_pinba::tag_info_fetch_row(unsigned char *) /* {{{ */
{
  TAG_INFO_FETCH_TOP_BLOCK(tag_info, tag);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* tag_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen(index), &my_charset_bin);
          break;
        case 1: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 2: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 3: /* hit_count */
          (*field)->set_notnull();
          (*field)->store((long)data->hit_count);
          break;
        case 4: /* hit_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->hit_count / (float)report->std.time_interval);
          break;
        case 5: /* timer_value */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->timer_value));
          break;
        case 6: /* timer_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->hit_count / 2));
          break;
        case 7: /* ru_utime_value */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)timeval_to_float(data->ru_utime_value), 1000));
          break;
        case 8: /* ru_stime_value */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)timeval_to_float(data->ru_stime_value), 1000));
          break;
        case 9: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(9, data->histogram_data, data->hit_count)
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::tag2_info_fetch_row(unsigned char *) /* {{{ */
{
  TAG_INFO_FETCH_TOP_BLOCK(tag2_info, tag);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* tag1_value */
          (*field)->set_notnull();
          (*field)->store((const char *)data->tag1_value, strlen((const char *)data->tag1_value),
                          &my_charset_bin);
          break;
        case 1: /* tag2_value */
          (*field)->set_notnull();
          (*field)->store((const char *)data->tag2_value, strlen((const char *)data->tag2_value),
                          &my_charset_bin);
          break;
        case 2: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 3: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 4: /* hit_count */
          (*field)->set_notnull();
          (*field)->store((long)data->hit_count);
          break;
        case 5: /* hit_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->hit_count / (float)report->std.time_interval);
          break;
        case 6: /* timer_value */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->timer_value));
          break;
        case 7: /* timer_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->hit_count / 2));
          break;
        case 8: /* ru_utime_value */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)timeval_to_float(data->ru_utime_value), 1000));
          break;
        case 9: /* ru_stime_value */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)timeval_to_float(data->ru_stime_value), 1000));
          break;
        case 10: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(10, data->histogram_data, data->hit_count)
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

#define TAG_REPORT_TOP_BLOCK(report_name, kind, KEY_NAME)                                      \
  Field **field;                                                                               \
  pinba_saved_column_map_t old_map;                                                            \
  struct pinba_##report_name##_data *data = nullptr;                                           \
  pinba_##kind##_report *report;                                                               \
  void *key_map;                                                                               \
  char index_key[PINBA_##KEY_NAME##_SIZE + 1] = {0};                                           \
  char index[PINBA_MAX_LINE_LEN] = {0};                                                        \
  char index_value[PINBA_MAX_LINE_LEN] = {0};                                                  \
  int __attribute__((unused)) index_value_len;                                                 \
                                                                                               \
  DBUG_ENTER("ha_pinba:: ##report_name## _fetch_row");                                         \
                                                                                               \
  if (!share->params || share->params[0][0] == '\0') {                                         \
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);                                                        \
  }                                                                                            \
                                                                                               \
  report = pinba_get_##kind##_report(share);                                                   \
  if (!report) {                                                                               \
    DBUG_RETURN(HA_ERR_END_OF_FILE);                                                           \
  }                                                                                            \
                                                                                               \
  pthread_rwlock_rdlock(&report->std.lock);                                                    \
  if (this_index[0].str.val == nullptr) {                                                      \
    key_map = pinba_map_first(report->results, index_key, sizeof(index_key));                  \
                                                                                               \
    if (!key_map) {                                                                            \
      pthread_rwlock_unlock(&report->std.lock);                                                \
      DBUG_RETURN(HA_ERR_END_OF_FILE);                                                         \
    }                                                                                          \
                                                                                               \
    data = (struct pinba_##report_name##_data *)pinba_map_first(key_map, index);               \
    if (!data) {                                                                               \
      pthread_rwlock_unlock(&report->std.lock);                                                \
      DBUG_RETURN(HA_ERR_END_OF_FILE);                                                         \
    }                                                                                          \
    this_index[0].str.val = strdup(index_key);                                                 \
  } else {                                                                                     \
    snprintf(index_key, sizeof(index_key), "%s", this_index[0].str.val);                       \
                                                                                               \
    key_map = pinba_map_get(report->results, index_key);                                       \
    if (!key_map) {                                                                            \
      pthread_rwlock_unlock(&report->std.lock);                                                \
      DBUG_RETURN(HA_ERR_END_OF_FILE);                                                         \
    }                                                                                          \
                                                                                               \
  repeat_with_next_key:                                                                        \
    if (this_index[0].subindex.val == nullptr) {                                               \
      index[0] = '\0';                                                                         \
      data = (struct pinba_##report_name##_data *)pinba_map_first(key_map, index);             \
    } else {                                                                                   \
      snprintf(index, sizeof(index), "%s", this_index[0].subindex.val);                        \
      data = (struct pinba_##report_name##_data *)pinba_map_next(key_map, index);              \
      free(this_index[0].subindex.val);                                                        \
      this_index[0].subindex.val = nullptr;                                                    \
    }                                                                                          \
                                                                                               \
    if (UNLIKELY(!data)) {                                                                     \
      key_map = pinba_map_next(report->results, index_key, sizeof(index_key));                 \
      free(this_index[0].str.val);                                                             \
      this_index[0].str.val = nullptr;                                                         \
                                                                                               \
      if (key_map) {                                                                           \
        this_index[0].str.val = strdup(index_key);                                             \
        free(this_index[0].subindex.val);                                                      \
        this_index[0].subindex.val = nullptr;                                                  \
        goto repeat_with_next_key;                                                             \
      } else {                                                                                 \
        pthread_rwlock_unlock(&report->std.lock);                                              \
        DBUG_RETURN(HA_ERR_END_OF_FILE);                                                       \
      }                                                                                        \
    }                                                                                          \
  }                                                                                            \
                                                                                               \
  index_value_len = snprintf(index_value, sizeof(index_value) - 1, "%s|%s", index_key, index); \
                                                                                               \
  this_index[0].subindex.val = strdup(index);                                                  \
                                                                                               \
  old_map = PINBA_TMP_USE_ALL_COLUMNS(table, table->write_set);

inline int ha_pinba::tag_report_fetch_row(unsigned char *) /* {{{ */
{
  TAG_REPORT_TOP_BLOCK(tag_report, tag, SCRIPT_NAME);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* script_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->script_name, strlen((const char *)data->script_name),
                          &my_charset_bin);
          break;
        case 1: /* tag_value */
          (*field)->set_notnull();
          (*field)->store((const char *)data->tag_value, strlen((const char *)data->tag_value),
                          &my_charset_bin);
          break;
        case 2: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 3: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 4: /* hit_count */
          (*field)->set_notnull();
          (*field)->store((long)data->hit_count);
          break;
        case 5: /* hit_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->hit_count / (float)report->std.time_interval);
          break;
        case 6: /* timer_value */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->timer_value));
          break;
        case 7: /* timer_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->hit_count / 2));
          break;
        case 8: /* ru_utime_value */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)timeval_to_float(data->ru_utime_value), 1000));
          break;
        case 9: /* ru_stime_value */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)timeval_to_float(data->ru_stime_value), 1000));
          break;
        case 10: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index_value, index_value_len, &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(10, data->histogram_data, data->hit_count)
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::tag2_report_fetch_row(unsigned char *) /* {{{ */
{
  TAG_REPORT_TOP_BLOCK(tag2_report, tag, SCRIPT_NAME);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* script_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->script_name, strlen((const char *)data->script_name),
                          &my_charset_bin);
          break;
        case 1: /* tag1_value */
          (*field)->set_notnull();
          (*field)->store((const char *)data->tag1_value, strlen((const char *)data->tag1_value),
                          &my_charset_bin);
          break;
        case 2: /* tag2_value */
          (*field)->set_notnull();
          (*field)->store((const char *)data->tag2_value, strlen((const char *)data->tag2_value),
                          &my_charset_bin);
          break;
        case 3: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 4: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 5: /* hit_count */
          (*field)->set_notnull();
          (*field)->store((long)data->hit_count);
          break;
        case 6: /* hit_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->hit_count / (float)report->std.time_interval);
          break;
        case 7: /* timer_value */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->timer_value));
          break;
        case 8: /* timer_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->hit_count / 2));
          break;
        case 9: /* ru_utime_value */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)timeval_to_float(data->ru_utime_value), 1000));
          break;
        case 10: /* ru_stime_value */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)timeval_to_float(data->ru_stime_value), 1000));
          break;
        case 11: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index_value, index_value_len, &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(11, data->histogram_data, data->hit_count)
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::tag_report2_fetch_row(unsigned char *) /* {{{ */
{
  TAG_REPORT_TOP_BLOCK(tag_report2, tag, SCRIPT_NAME);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* script_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->script_name, strlen((const char *)data->script_name),
                          &my_charset_bin);
          break;
        case 1: /* tag_value */
          (*field)->set_notnull();
          (*field)->store((const char *)data->tag_value, strlen((const char *)data->tag_value),
                          &my_charset_bin);
          break;
        case 2: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 3: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 4: /* hit_count */
          (*field)->set_notnull();
          (*field)->store((long)data->hit_count);
          break;
        case 5: /* hit_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->hit_count / (float)report->std.time_interval);
          break;
        case 6: /* timer_value */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->timer_value));
          break;
        case 7: /* hostname */
          (*field)->set_notnull();
          (*field)->store((const char *)data->hostname, strlen((const char *)data->hostname),
                          &my_charset_bin);
          break;
        case 8: /* server_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->server_name, strlen((const char *)data->server_name),
                          &my_charset_bin);
          break;
        case 9: /* timer_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->hit_count / 2));
          break;
        case 10: /* ru_utime_value */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)timeval_to_float(data->ru_utime_value), 1000));
          break;
        case 11: /* ru_stime_value */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)timeval_to_float(data->ru_stime_value), 1000));
          break;
        case 12: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index_value, index_value_len, &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(12, data->histogram_data, data->hit_count)
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::tag2_report2_fetch_row(unsigned char *) /* {{{ */
{
  TAG_REPORT_TOP_BLOCK(tag2_report2, tag, SCRIPT_NAME);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* script_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->script_name, strlen((const char *)data->script_name),
                          &my_charset_bin);
          break;
        case 1: /* tag1_value */
          (*field)->set_notnull();
          (*field)->store((const char *)data->tag1_value, strlen((const char *)data->tag1_value),
                          &my_charset_bin);
          break;
        case 2: /* tag2_value */
          (*field)->set_notnull();
          (*field)->store((const char *)data->tag2_value, strlen((const char *)data->tag2_value),
                          &my_charset_bin);
          break;
        case 3: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 4: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 5: /* hit_count */
          (*field)->set_notnull();
          (*field)->store((long)data->hit_count);
          break;
        case 6: /* hit_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->hit_count / (float)report->std.time_interval);
          break;
        case 7: /* timer_value */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->timer_value));
          break;
        case 8: /* hostname */
          (*field)->set_notnull();
          (*field)->store((const char *)data->hostname, strlen((const char *)data->hostname),
                          &my_charset_bin);
          break;
        case 9: /* server_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->server_name, strlen((const char *)data->server_name),
                          &my_charset_bin);
          break;
        case 10: /* timer_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->hit_count / 2));
          break;
        case 11: /* ru_utime_value */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)timeval_to_float(data->ru_utime_value), 1000));
          break;
        case 12: /* ru_stime_value */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)timeval_to_float(data->ru_stime_value), 1000));
          break;
        case 13: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index_value, index_value_len, &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(13, data->histogram_data, data->hit_count)
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

#define TAG_REPORT_TOP_BLOCK_BY_KEY(report_name, kind, KEY_NAME)                               \
  Field **field;                                                                               \
  pinba_saved_column_map_t old_map;                                                            \
  struct pinba_##report_name##_data *data;                                                     \
  pinba_##kind##_report *report;                                                               \
  void *key_map;                                                                               \
  char index_key[PINBA_##KEY_NAME##_SIZE + 1] = {0};                                           \
  char index[PINBA_MAX_LINE_LEN] = {0};                                                        \
  char index_value[PINBA_MAX_LINE_LEN] = {0};                                                  \
  int __attribute__((unused)) index_value_len;                                                 \
                                                                                               \
  DBUG_ENTER("ha_pinba:: ##report_name## _fetch_row_by_key");                                  \
                                                                                               \
  if (!share->params || share->params[0][0] == '\0') {                                         \
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);                                                        \
  }                                                                                            \
                                                                                               \
  report = pinba_get_##kind##_report(share);                                                   \
  if (!report) {                                                                               \
    DBUG_RETURN(HA_ERR_END_OF_FILE);                                                           \
  }                                                                                            \
                                                                                               \
  pthread_rwlock_rdlock(&report->std.lock);                                                    \
  if (!this_index[0].str.val) {                                                                \
    key_map = pinba_map_first(report->results, index_key, sizeof(index_key));                  \
    if (LIKELY(key_map != nullptr)) {                                                          \
      this_index[0].str.val = strdup(index_key);                                               \
    }                                                                                          \
  } else {                                                                                     \
    key_map = pinba_map_get(report->results, this_index[0].str.val);                           \
  }                                                                                            \
                                                                                               \
  if (UNLIKELY(!key_map)) {                                                                    \
    pthread_rwlock_unlock(&report->std.lock);                                                  \
    DBUG_RETURN(HA_ERR_END_OF_FILE);                                                           \
  }                                                                                            \
                                                                                               \
  if (this_index[0].subindex.val == nullptr) {                                                 \
    data = (struct pinba_##report_name##_data *)pinba_map_first(key_map, index);               \
  } else {                                                                                     \
    snprintf(index, sizeof(index), "%s", this_index[0].subindex.val);                          \
    data = (struct pinba_##report_name##_data *)pinba_map_next(key_map, index);                \
    free(this_index[0].subindex.val);                                                          \
    this_index[0].subindex.val = nullptr;                                                      \
  }                                                                                            \
                                                                                               \
  if (UNLIKELY(!data)) {                                                                       \
    pthread_rwlock_unlock(&report->std.lock);                                                  \
    DBUG_RETURN(HA_ERR_END_OF_FILE);                                                           \
  }                                                                                            \
                                                                                               \
  this_index[0].subindex.val = strdup(index);                                                  \
  index_value_len = snprintf(index_value, sizeof(index_value) - 1, "%s|%s", index_key, index); \
                                                                                               \
  old_map = PINBA_TMP_USE_ALL_COLUMNS(table, table->write_set);

inline int ha_pinba::tag_report_fetch_row_by_script(unsigned char *, const char *, uint) /* {{{ */
{
  TAG_REPORT_TOP_BLOCK_BY_KEY(tag_report, tag, SCRIPT_NAME);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* script_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->script_name, strlen((const char *)data->script_name),
                          &my_charset_bin);
          break;
        case 1: /* tag_value */
          (*field)->set_notnull();
          (*field)->store((const char *)data->tag_value, strlen((const char *)data->tag_value),
                          &my_charset_bin);
          break;
        case 2: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 3: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 4: /* hit_count */
          (*field)->set_notnull();
          (*field)->store((long)data->hit_count);
          break;
        case 5: /* hit_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->hit_count / (float)report->std.time_interval);
          break;
        case 6: /* timer_value */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->timer_value));
          break;
        case 7: /* timer_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->hit_count / 2));
          break;
        case 8: /* ru_utime_value */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)timeval_to_float(data->ru_utime_value), 1000));
          break;
        case 9: /* ru_stime_value */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)timeval_to_float(data->ru_stime_value), 1000));
          break;
        case 10: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index_value, index_value_len, &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(10, data->histogram_data, data->hit_count)
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::tag2_report_fetch_row_by_script(unsigned char *, const char *, uint) /* {{{ */
{
  TAG_REPORT_TOP_BLOCK_BY_KEY(tag2_report, tag, SCRIPT_NAME);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* script_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->script_name, strlen((const char *)data->script_name),
                          &my_charset_bin);
          break;
        case 1: /* tag1_value */
          (*field)->set_notnull();
          (*field)->store((const char *)data->tag1_value, strlen((const char *)data->tag1_value),
                          &my_charset_bin);
          break;
        case 2: /* tag2_value */
          (*field)->set_notnull();
          (*field)->store((const char *)data->tag2_value, strlen((const char *)data->tag2_value),
                          &my_charset_bin);
          break;
        case 3: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 4: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 5: /* hit_count */
          (*field)->set_notnull();
          (*field)->store((long)data->hit_count);
          break;
        case 6: /* hit_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->hit_count / (float)report->std.time_interval);
          break;
        case 7: /* timer_value */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->timer_value));
          break;
        case 8: /* timer_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->hit_count / 2));
          break;
        case 9: /* ru_utime_value */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)timeval_to_float(data->ru_utime_value), 1000));
          break;
        case 10: /* ru_stime_value */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)timeval_to_float(data->ru_stime_value), 1000));
          break;
        case 11: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index_value, index_value_len, &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(11, data->histogram_data, data->hit_count)
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::tag_report2_fetch_row_by_script(unsigned char *, const char *, uint) /* {{{ */
{
  TAG_REPORT_TOP_BLOCK_BY_KEY(tag_report2, tag, SCRIPT_NAME);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* script_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->script_name, strlen((const char *)data->script_name),
                          &my_charset_bin);
          break;
        case 1: /* tag_value */
          (*field)->set_notnull();
          (*field)->store((const char *)data->tag_value, strlen((const char *)data->tag_value),
                          &my_charset_bin);
          break;
        case 2: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 3: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 4: /* hit_count */
          (*field)->set_notnull();
          (*field)->store((long)data->hit_count);
          break;
        case 5: /* hit_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->hit_count / (float)report->std.time_interval);
          break;
        case 6: /* timer_value */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->timer_value));
          break;
        case 7: /* hostname */
          (*field)->set_notnull();
          (*field)->store((const char *)data->hostname, strlen((const char *)data->hostname),
                          &my_charset_bin);
          break;
        case 8: /* server_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->server_name, strlen((const char *)data->server_name),
                          &my_charset_bin);
          break;
        case 9: /* timer_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->hit_count / 2));
          break;
        case 10: /* ru_utime_value */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)timeval_to_float(data->ru_utime_value), 1000));
          break;
        case 11: /* ru_stime_value */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)timeval_to_float(data->ru_stime_value), 1000));
          break;
        case 12: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index_value, index_value_len, &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(12, data->histogram_data, data->hit_count)
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::tag2_report2_fetch_row_by_script(unsigned char *, const char *, uint) /* {{{ */
{
  TAG_REPORT_TOP_BLOCK_BY_KEY(tag2_report2, tag, SCRIPT_NAME);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* script_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->script_name, strlen((const char *)data->script_name),
                          &my_charset_bin);
          break;
        case 1: /* tag1_value */
          (*field)->set_notnull();
          (*field)->store((const char *)data->tag1_value, strlen((const char *)data->tag1_value),
                          &my_charset_bin);
          break;
        case 2: /* tag2_value */
          (*field)->set_notnull();
          (*field)->store((const char *)data->tag2_value, strlen((const char *)data->tag2_value),
                          &my_charset_bin);
          break;
        case 3: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 4: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 5: /* hit_count */
          (*field)->set_notnull();
          (*field)->store((long)data->hit_count);
          break;
        case 6: /* hit_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->hit_count / (float)report->std.time_interval);
          break;
        case 7: /* timer_value */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->timer_value));
          break;
        case 8: /* hostname */
          (*field)->set_notnull();
          (*field)->store((const char *)data->hostname, strlen((const char *)data->hostname),
                          &my_charset_bin);
          break;
        case 9: /* server_name */
          (*field)->set_notnull();
          (*field)->store((const char *)data->server_name, strlen((const char *)data->server_name),
                          &my_charset_bin);
          break;
        case 10: /* timer_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->hit_count / 2));
          break;
        case 11: /* ru_utime_value */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)timeval_to_float(data->ru_utime_value), 1000));
          break;
        case 12: /* ru_stime_value */
          (*field)->set_notnull();
          (*field)->store(pinba_round((float)timeval_to_float(data->ru_stime_value), 1000));
          break;
        case 13: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index_value, index_value_len, &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(13, data->histogram_data, data->hit_count)
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::tagN_info_fetch_row(unsigned char *) /* {{{ */
{
  Field **field;
  pinba_saved_column_map_t old_map;
  struct pinba_tagN_info_data *data;
  pinba_tag_report *report;
  char *index;

  DBUG_ENTER("ha_pinba::tagN_info_fetch_row");

  if (!share->params || share->params[0][0] == '\0') {
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);
  }

  report = pinba_get_tag_report(share);
  if (!report) {
    DBUG_RETURN(HA_ERR_END_OF_FILE);
  }

  index = (char *)calloc(report->tags_cnt, PINBA_TAG_VALUE_SIZE + 1);
  if (!index) {
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);
  }

  pthread_rwlock_rdlock(&report->std.lock);
  if (this_index[0].position == 0) {
    data = (struct pinba_tagN_info_data *)pinba_map_first(report->results, index);
  } else {
    snprintf(index, (size_t)(report->tags_cnt * (PINBA_TAG_VALUE_SIZE + 1)), "%s",
             (char *)this_index[0].str.val);
    data = (struct pinba_tagN_info_data *)pinba_map_next(report->results, index);
    free(this_index[0].str.val);
    this_index[0].str.val = nullptr;
  }

  if (UNLIKELY(!data)) {
    free(index);
    pthread_rwlock_unlock(&report->std.lock);
    DBUG_RETURN(HA_ERR_END_OF_FILE);
  }

  this_index[0].str.val = strdup(index);
  this_index[0].position++;

  old_map = PINBA_TMP_USE_ALL_COLUMNS(table, table->write_set);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      if (PINBA_FIELD_INDEX(*field) < report->tags_cnt) { /* tagN_value */
        const char *tag_value =
            (const char *)data->tag_value + (PINBA_FIELD_INDEX(*field)) * PINBA_TAG_VALUE_SIZE;
        (*field)->set_notnull();
        (*field)->store(tag_value, strlen(tag_value), &my_charset_bin);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt) { /* req_count */
        (*field)->set_notnull();
        (*field)->store((long)data->req_count);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 1) { /* req_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)data->req_count / (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 2) { /* hit_count */
        (*field)->set_notnull();
        (*field)->store((long)data->hit_count);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 3) { /* hit_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)data->hit_count / (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 4) { /* timer_value */
        (*field)->set_notnull();
        (*field)->store(timeval_to_float(data->timer_value));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 5) { /* timer_median */
        (*field)->set_notnull();
        (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                              data->hit_count / 2));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 6) { /* ru_utime_value */
        (*field)->set_notnull();
        (*field)->store(pinba_round((float)timeval_to_float(data->ru_utime_value), 1000));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 7) { /* ru_stime_value */
        (*field)->set_notnull();
        (*field)->store(pinba_round((float)timeval_to_float(data->ru_stime_value), 1000));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 8) { /* index_value */
        (*field)->set_notnull();
        (*field)->store((const char *)index, strlen(index), &my_charset_bin);
      } else {
        REPORT_PERCENTILE_FIELD(report->tags_cnt + 8, data->histogram_data, data->hit_count)
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  free(index);
  DBUG_RETURN(0);
}
/* }}} */

#define TAGN_REPORT_TOP_BLOCK(report_name, kind, KEY_NAME)                           \
  Field **field;                                                                     \
  pinba_saved_column_map_t old_map;                                                  \
  struct pinba_##report_name##_data *data;                                           \
  pinba_##kind##_report *report;                                                     \
  void *key_map;                                                                     \
  char index_key[PINBA_##KEY_NAME##_SIZE + 1] = {0};                                 \
  char *index;                                                                       \
  int __attribute__((unused)) index_value_len;                                       \
                                                                                     \
  DBUG_ENTER("ha_pinba:: ##report_name## _fetch_row");                               \
                                                                                     \
  if (!share->params || share->params[0][0] == '\0') {                               \
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);                                              \
  }                                                                                  \
                                                                                     \
  report = pinba_get_##kind##_report(share);                                         \
  if (!report) {                                                                     \
    DBUG_RETURN(HA_ERR_END_OF_FILE);                                                 \
  }                                                                                  \
                                                                                     \
  index = (char *)calloc(report->tags_cnt, PINBA_TAG_VALUE_SIZE + 1);                \
  if (!index) {                                                                      \
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);                                              \
  }                                                                                  \
                                                                                     \
  pthread_rwlock_rdlock(&report->std.lock);                                          \
  if (this_index[0].str.val == nullptr) {                                            \
    key_map = pinba_map_first(report->results, index_key, sizeof(index_key));        \
    if (!key_map) {                                                                  \
      free(index);                                                                   \
      pthread_rwlock_unlock(&report->std.lock);                                      \
      DBUG_RETURN(HA_ERR_END_OF_FILE);                                               \
    }                                                                                \
                                                                                     \
    data = (struct pinba_##report_name##_data *)pinba_map_first(key_map, index);     \
    if (!data) {                                                                     \
      free(index);                                                                   \
      pthread_rwlock_unlock(&report->std.lock);                                      \
      DBUG_RETURN(HA_ERR_END_OF_FILE);                                               \
    }                                                                                \
    this_index[0].str.val = strdup(index_key);                                       \
  } else {                                                                           \
    snprintf(index_key, sizeof(index_key), "%s", this_index[0].str.val);             \
    key_map = pinba_map_get(report->results, index_key);                             \
    if (!key_map) {                                                                  \
      free(index);                                                                   \
      pthread_rwlock_unlock(&report->std.lock);                                      \
      DBUG_RETURN(HA_ERR_END_OF_FILE);                                               \
    }                                                                                \
                                                                                     \
  repeat_with_next_key:                                                              \
    if (this_index[0].subindex.val == nullptr) {                                     \
      index[0] = '\0';                                                               \
      data = (struct pinba_##report_name##_data *)pinba_map_first(key_map, index);   \
    } else {                                                                         \
      snprintf(index, (size_t)(report->tags_cnt * (PINBA_TAG_VALUE_SIZE + 1)), "%s", \
               this_index[0].subindex.val);                                          \
      data = (struct pinba_##report_name##_data *)pinba_map_next(key_map, index);    \
      free(this_index[0].subindex.val);                                              \
      this_index[0].subindex.val = nullptr;                                          \
    }                                                                                \
                                                                                     \
    if (UNLIKELY(!data)) {                                                           \
      key_map = pinba_map_next(report->results, index_key, sizeof(index_key));       \
      free(this_index[0].str.val);                                                   \
      this_index[0].str.val = nullptr;                                               \
      if (key_map) {                                                                 \
        this_index[0].str.val = strdup(index_key);                                   \
        free(this_index[0].subindex.val);                                            \
        this_index[0].subindex.val = nullptr;                                        \
        goto repeat_with_next_key;                                                   \
      } else {                                                                       \
        free(index);                                                                 \
        pthread_rwlock_unlock(&report->std.lock);                                    \
        DBUG_RETURN(HA_ERR_END_OF_FILE);                                             \
      }                                                                              \
    }                                                                                \
  }                                                                                  \
                                                                                     \
  this_index[0].subindex.val = strdup(index);                                        \
                                                                                     \
  old_map = PINBA_TMP_USE_ALL_COLUMNS(table, table->write_set);

inline int ha_pinba::tagN_report_fetch_row(unsigned char *) /* {{{ */
{
  TAGN_REPORT_TOP_BLOCK(tagN_report, tag, SCRIPT_NAME);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      if (PINBA_FIELD_INDEX(*field) == 0) { /* script_name */
        (*field)->set_notnull();
        (*field)->store((const char *)data->script_name, strlen((const char *)data->script_name),
                        &my_charset_bin);
      } else if (PINBA_FIELD_INDEX(*field) > 0 &&
                 PINBA_FIELD_INDEX(*field) <= report->tags_cnt) { /* tagN_value */
        const char *tag_value =
            (const char *)data->tag_value + (PINBA_FIELD_INDEX(*field) - 1) * PINBA_TAG_VALUE_SIZE;
        (*field)->set_notnull();
        (*field)->store(tag_value, strlen(tag_value), &my_charset_bin);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 1) { /* req_count */
        (*field)->set_notnull();
        (*field)->store((long)data->req_count);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 2) { /* req_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)data->req_count / (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 3) { /* hit_count */
        (*field)->set_notnull();
        (*field)->store((long)data->hit_count);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 4) { /* hit_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)data->hit_count / (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 5) { /* timer_value */
        (*field)->set_notnull();
        (*field)->store(timeval_to_float(data->timer_value));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 6) { /* timer_median */
        (*field)->set_notnull();
        (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                              data->hit_count / 2));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 7) { /* ru_utime_value */
        (*field)->set_notnull();
        (*field)->store(pinba_round((float)timeval_to_float(data->ru_utime_value), 1000));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 8) { /* ru_stime_value */
        (*field)->set_notnull();
        (*field)->store(pinba_round((float)timeval_to_float(data->ru_stime_value), 1000));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 9) { /* index_value */
        uint8_t *index_value;
        int index_value_alloc_len =
            PINBA_SCRIPT_NAME_SIZE + 1 + (PINBA_TAG_VALUE_SIZE + 1) * report->tags_cnt;

        index_value = (uint8_t *)malloc(index_value_alloc_len);
        if (!index_value) {
          (*field)->set_null();
        } else {
          index_value_len = snprintf((char *)index_value, index_value_alloc_len, "%s|%s",
                                     (char *)index_key, (char *)index);
          (*field)->set_notnull();
          (*field)->store((const char *)index_value, index_value_len, &my_charset_bin);
          free(index_value);
        }
      } else {
        REPORT_PERCENTILE_FIELD(report->tags_cnt + 9, data->histogram_data, data->hit_count)
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  free(index);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::tagN_report2_fetch_row(unsigned char *) /* {{{ */
{
  TAGN_REPORT_TOP_BLOCK(tagN_report2, tag, SCRIPT_NAME);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      if (PINBA_FIELD_INDEX(*field) == 0) { /* script_name */
        (*field)->set_notnull();
        (*field)->store((const char *)data->script_name, strlen((const char *)data->script_name),
                        &my_charset_bin);
      } else if (PINBA_FIELD_INDEX(*field) > 0 &&
                 PINBA_FIELD_INDEX(*field) <= report->tags_cnt) { /* tagN_value */
        const char *tag_value =
            (const char *)data->tag_value + (PINBA_FIELD_INDEX(*field) - 1) * PINBA_TAG_VALUE_SIZE;
        (*field)->set_notnull();
        (*field)->store(tag_value, strlen(tag_value), &my_charset_bin);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 1) { /* req_count */
        (*field)->set_notnull();
        (*field)->store((long)data->req_count);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 2) { /* req_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)data->req_count / (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 3) { /* hit_count */
        (*field)->set_notnull();
        (*field)->store((long)data->hit_count);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 4) { /* hit_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)data->hit_count / (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 5) { /* timer_value */
        (*field)->set_notnull();
        (*field)->store(timeval_to_float(data->timer_value));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 6) { /* hostname */
        (*field)->set_notnull();
        (*field)->store((const char *)data->hostname, strlen((const char *)data->hostname),
                        &my_charset_bin);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 7) { /* server_name */
        (*field)->set_notnull();
        (*field)->store((const char *)data->server_name, strlen((const char *)data->server_name),
                        &my_charset_bin);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 8) { /* timer_median */
        (*field)->set_notnull();
        (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                              data->hit_count / 2));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 9) { /* ru_utime_value */
        (*field)->set_notnull();
        (*field)->store(pinba_round((float)timeval_to_float(data->ru_utime_value), 1000));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 10) { /* ru_stime_value */
        (*field)->set_notnull();
        (*field)->store(pinba_round((float)timeval_to_float(data->ru_stime_value), 1000));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 11) { /* index_value */
        uint8_t *index_value;
        int index_value_alloc_len =
            PINBA_SCRIPT_NAME_SIZE + 1 + (PINBA_TAG_VALUE_SIZE + 1) * report->tags_cnt;

        index_value = (uint8_t *)malloc(index_value_alloc_len);
        if (!index_value) {
          (*field)->set_null();
        } else {
          index_value_len = snprintf((char *)index_value, index_value_alloc_len, "%s|%s",
                                     (char *)index_key, (char *)index);
          (*field)->set_notnull();
          (*field)->store((const char *)index_value, index_value_len, &my_charset_bin);
          free(index_value);
        }
      } else {
        REPORT_PERCENTILE_FIELD(report->tags_cnt + 11, data->histogram_data, data->hit_count)
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  free(index);
  DBUG_RETURN(0);
}
/* }}} */

#define TAGN_REPORT_TOP_BLOCK_BY_KEY(report_name, kind, KEY_NAME)                  \
  Field **field;                                                                   \
  pinba_saved_column_map_t old_map;                                                \
  struct pinba_##report_name##_data *data;                                         \
  pinba_##kind##_report *report;                                                   \
  void *key_map;                                                                   \
  char *index;                                                                     \
  int __attribute__((unused)) index_value_len;                                     \
                                                                                   \
  DBUG_ENTER("ha_pinba:: ##report_name## _fetch_row_by_key");                      \
                                                                                   \
  if (!share->params || share->params[0][0] == '\0') {                             \
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);                                            \
  }                                                                                \
                                                                                   \
  report = pinba_get_##kind##_report(share);                                       \
  if (!report) {                                                                   \
    DBUG_RETURN(HA_ERR_END_OF_FILE);                                               \
  }                                                                                \
                                                                                   \
  index = (char *)calloc(report->tags_cnt, PINBA_TAG_VALUE_SIZE + 1);              \
  if (!index) {                                                                    \
    DBUG_RETURN(HA_ERR_INTERNAL_ERROR);                                            \
  }                                                                                \
                                                                                   \
  pthread_rwlock_rdlock(&report->std.lock);                                        \
  if (!this_index[0].str.val) {                                                    \
    key_map = pinba_map_first(report->results, index);                             \
    if (UNLIKELY(!key_map)) {                                                      \
      free(index);                                                                 \
      pthread_rwlock_unlock(&report->std.lock);                                    \
      DBUG_RETURN(HA_ERR_END_OF_FILE);                                             \
    }                                                                              \
    this_index[0].str.val = strdup(index);                                         \
    index[0] = '\0';                                                               \
  } else {                                                                         \
    key_map = pinba_map_get(report->results, this_index[0].str.val);               \
    if (UNLIKELY(!key_map)) {                                                      \
      free(index);                                                                 \
      pthread_rwlock_unlock(&report->std.lock);                                    \
      DBUG_RETURN(HA_ERR_END_OF_FILE);                                             \
    }                                                                              \
  }                                                                                \
                                                                                   \
  if (this_index[0].subindex.val == nullptr) {                                     \
    data = (struct pinba_##report_name##_data *)pinba_map_first(key_map, index);   \
  } else {                                                                         \
    snprintf(index, (size_t)(report->tags_cnt * (PINBA_TAG_VALUE_SIZE + 1)), "%s", \
             this_index[0].subindex.val);                                          \
    data = (struct pinba_##report_name##_data *)pinba_map_next(key_map, index);    \
    free(this_index[0].subindex.val);                                              \
    this_index[0].subindex.val = nullptr;                                          \
  }                                                                                \
                                                                                   \
  if (UNLIKELY(!key_map)) {                                                        \
    free(index);                                                                   \
    pthread_rwlock_unlock(&report->std.lock);                                      \
    DBUG_RETURN(HA_ERR_END_OF_FILE);                                               \
  }                                                                                \
                                                                                   \
  this_index[0].subindex.val = strdup(index);                                      \
  old_map = PINBA_TMP_USE_ALL_COLUMNS(table, table->write_set);

inline int ha_pinba::tagN_report_fetch_row_by_script(unsigned char *, const char *, uint) /* {{{ */
{
  TAGN_REPORT_TOP_BLOCK_BY_KEY(tagN_report, tag, SCRIPT_NAME);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      if (PINBA_FIELD_INDEX(*field) == 0) { /* script_name */
        (*field)->set_notnull();
        (*field)->store((const char *)data->script_name, strlen((const char *)data->script_name),
                        &my_charset_bin);
      } else if (PINBA_FIELD_INDEX(*field) > 0 &&
                 PINBA_FIELD_INDEX(*field) <= report->tags_cnt) { /* tagN_value */
        const char *tag_value =
            (const char *)data->tag_value + (PINBA_FIELD_INDEX(*field) - 1) * PINBA_TAG_VALUE_SIZE;
        (*field)->set_notnull();
        (*field)->store(tag_value, strlen(tag_value), &my_charset_bin);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 1) { /* req_count */
        (*field)->set_notnull();
        (*field)->store((long)data->req_count);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 2) { /* req_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)data->req_count / (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 3) { /* hit_count */
        (*field)->set_notnull();
        (*field)->store((long)data->hit_count);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 4) { /* hit_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)data->hit_count / (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 5) { /* timer_value */
        (*field)->set_notnull();
        (*field)->store(timeval_to_float(data->timer_value));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 6) { /* timer_median */
        (*field)->set_notnull();
        (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                              data->hit_count / 2));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 7) { /* ru_utime_value */
        (*field)->set_notnull();
        (*field)->store(pinba_round((float)timeval_to_float(data->ru_utime_value), 1000));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 8) { /* ru_stime_value */
        (*field)->set_notnull();
        (*field)->store(pinba_round((float)timeval_to_float(data->ru_stime_value), 1000));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 9) { /* index_value */
        uint8_t *index_value;
        int index_value_alloc_len =
            PINBA_SCRIPT_NAME_SIZE + 1 + (PINBA_TAG_VALUE_SIZE + 1) * report->tags_cnt;

        index_value = (uint8_t *)malloc(index_value_alloc_len);
        if (!index_value) {
          (*field)->set_null();
        } else {
          index_value_len = snprintf((char *)index_value, index_value_alloc_len, "%s|%s",
                                     (char *)this_index[0].str.val, (char *)index);
          (*field)->set_notnull();
          (*field)->store((const char *)index_value, index_value_len, &my_charset_bin);
          free(index_value);
        }
      } else {
        REPORT_PERCENTILE_FIELD(report->tags_cnt + 9, data->histogram_data, data->hit_count)
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  free(index);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::tagN_report2_fetch_row_by_script(unsigned char *, const char *, uint) /* {{{ */
{
  TAGN_REPORT_TOP_BLOCK_BY_KEY(tagN_report2, tag, SCRIPT_NAME);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      if (PINBA_FIELD_INDEX(*field) == 0) { /* script_name */
        (*field)->set_notnull();
        (*field)->store((const char *)data->script_name, strlen((const char *)data->script_name),
                        &my_charset_bin);
      } else if (PINBA_FIELD_INDEX(*field) > 0 &&
                 PINBA_FIELD_INDEX(*field) <= report->tags_cnt) { /* tagN_value */
        const char *tag_value =
            (const char *)data->tag_value + (PINBA_FIELD_INDEX(*field) - 1) * PINBA_TAG_VALUE_SIZE;
        (*field)->set_notnull();
        (*field)->store(tag_value, strlen(tag_value), &my_charset_bin);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 1) { /* req_count */
        (*field)->set_notnull();
        (*field)->store((long)data->req_count);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 2) { /* req_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)data->req_count / (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 3) { /* hit_count */
        (*field)->set_notnull();
        (*field)->store((long)data->hit_count);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 4) { /* hit_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)data->hit_count / (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 5) { /* timer_value */
        (*field)->set_notnull();
        (*field)->store(timeval_to_float(data->timer_value));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 6) { /* hostname */
        (*field)->set_notnull();
        (*field)->store((const char *)data->hostname, strlen((const char *)data->hostname),
                        &my_charset_bin);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 7) { /* server_name */
        (*field)->set_notnull();
        (*field)->store((const char *)data->server_name, strlen((const char *)data->server_name),
                        &my_charset_bin);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 8) { /* timer_median */
        (*field)->set_notnull();
        (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                              data->hit_count / 2));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 9) { /* ru_utime_value */
        (*field)->set_notnull();
        (*field)->store(pinba_round((float)timeval_to_float(data->ru_utime_value), 1000));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 10) { /* ru_stime_value */
        (*field)->set_notnull();
        (*field)->store(pinba_round((float)timeval_to_float(data->ru_stime_value), 1000));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 11) { /* index_value */
        uint8_t *index_value;
        int index_value_alloc_len =
            PINBA_SCRIPT_NAME_SIZE + 1 + (PINBA_TAG_VALUE_SIZE + 1) * report->tags_cnt;

        index_value = (uint8_t *)malloc(index_value_alloc_len);
        if (!index_value) {
          (*field)->set_null();
        } else {
          index_value_len = snprintf((char *)index_value, index_value_alloc_len, "%s|%s",
                                     (char *)this_index[0].str.val, (char *)index);
          (*field)->set_notnull();
          (*field)->store((const char *)index_value, index_value_len, &my_charset_bin);
          free(index_value);
        }
      } else {
        REPORT_PERCENTILE_FIELD(report->tags_cnt + 11, data->histogram_data, data->hit_count)
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  free(index);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::histogram_fetch_row(unsigned char *) /* {{{ */
{
  Field **field;
  pinba_saved_column_map_t old_map;
  pinba_report *report;
  void *histogram_data;
  int position;
  pinba_std_report *std;
  unsigned long results_cnt;
  size_t value;

  DBUG_ENTER("ha_pinba::histogram_fetch_row");

  if (this_index[0].position >= D->settings.histogram_size) {
    DBUG_RETURN(HA_ERR_END_OF_FILE);
  }

  position = this_index[0].position;

  if (share->report_kind == PINBA_BASE_REPORT_KIND) {
    report = pinba_get_report(share);

    if (!report) {
      DBUG_RETURN(HA_ERR_END_OF_FILE);
    }

    pthread_rwlock_rdlock(&report->std.lock);

    std = (pinba_std_report *)report;

    if (share->hv_table_type == PINBA_TABLE_REPORT_INFO) {
      histogram_data = std->histogram_data;
      results_cnt = report->std.results_cnt;
    } else {
      DBUG_RETURN(HA_ERR_END_OF_FILE);
    }
  } else {
    DBUG_RETURN(HA_ERR_END_OF_FILE);
  }

  old_map = PINBA_TMP_USE_ALL_COLUMNS(table, table->write_set);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* index value */
          /* nullptr */
          break;
        case 1: /* histogram index */
          (*field)->set_notnull();
          (*field)->store((long)position);
          break;
        case 2: /* time_value */
          (*field)->set_notnull();
          (*field)->store((double)std->histogram_segment * position);
          break;
        case 3: /* count */
          (*field)->set_notnull();
          (*field)->store((long)pinba_lmap_get(histogram_data, position));
          break;
        case 4: /* cnt_percent */
          (*field)->set_notnull();
          value = (size_t)pinba_lmap_get(histogram_data, position);
          if (value > 0) {
            (*field)->store(((float)value / (float)results_cnt) * 100.0);
          } else {
            (*field)->store((float)0);
          }
          break;
        default:
          (*field)->set_null();
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);

  this_index[0].position++;

  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::histogram_fetch_row_by_key(unsigned char *, const char *, uint) /* {{{ */
{
  Field **field;
  pinba_saved_column_map_t old_map;
  pinba_report *report = nullptr;
  pinba_tag_report *tag_report = nullptr;
  void *histogram_data;
  int position;
  pinba_std_report *std;
  unsigned long results_cnt;
  size_t value;

  DBUG_ENTER("ha_pinba::histogram_fetch_row_by_key");

  if (this_index[0].position >= D->settings.histogram_size) {
    free(this_index[0].str.val);
    this_index[0].str.val = nullptr;
    DBUG_RETURN(HA_ERR_END_OF_FILE);
  }

  position = this_index[0].position;

  if (share->report_kind == PINBA_BASE_REPORT_KIND) {
    struct pinba_report_data_header *header;

    report = pinba_get_report(share);
    if (!report) {
      free(this_index[0].str.val);
      this_index[0].str.val = nullptr;
      DBUG_RETURN(HA_ERR_END_OF_FILE);
    }

    pthread_rwlock_rdlock(&report->std.lock);

    std = (pinba_std_report *)report;

    header =
        (struct pinba_report_data_header *)pinba_map_get(report->results, this_index[0].str.val);
    if (UNLIKELY(!header)) {
      free(this_index[0].str.val);
      this_index[0].str.val = nullptr;
      pthread_rwlock_unlock(&report->std.lock);
      DBUG_RETURN(HA_ERR_END_OF_FILE);
    }

    histogram_data = header->histogram_data;
    results_cnt = header->req_count;
  } else {
    struct pinba_tag_report_data_header *header;

    tag_report = pinba_get_tag_report(share);
    if (!tag_report) {
      DBUG_RETURN(HA_ERR_END_OF_FILE);
    }

    pthread_rwlock_rdlock(&tag_report->std.lock);

    std = (pinba_std_report *)tag_report;

    if (share->hv_table_type == PINBA_TABLE_TAG_REPORT ||
        share->hv_table_type == PINBA_TABLE_TAG2_REPORT ||
        share->hv_table_type == PINBA_TABLE_TAG_REPORT2 ||
        share->hv_table_type == PINBA_TABLE_TAG2_REPORT2) {
      /* only these tables atm have indexes by script, so we have to recreate and use them instead
       * of a composite index */
      char index_script[PINBA_SCRIPT_NAME_SIZE + 1] = {0};
      char index_tag[PINBA_MAX_LINE_LEN] = {0};
      void *key_map;
      char *p;
      int script_len, tag_len;

      if (!this_index[0].str.val) {
        pthread_rwlock_unlock(&tag_report->std.lock);
        DBUG_RETURN(HA_ERR_END_OF_FILE);
      }

      p = strchr(this_index[0].str.val, '|');
      if (!p) {
        free(this_index[0].str.val);
        this_index[0].str.val = nullptr;
        pthread_rwlock_unlock(&tag_report->std.lock);
        DBUG_RETURN(HA_ERR_END_OF_FILE);
      }

      script_len = snprintf(index_script, PINBA_SCRIPT_NAME_SIZE, "%.*s",
                            (int)(p - this_index[0].str.val), this_index[0].str.val);
      index_script[script_len] = '\0';
      tag_len = snprintf((char *)index_tag, PINBA_MAX_LINE_LEN, "%s", p + 1 /* skip the '|' */);
      index_tag[tag_len] = '\0';

      key_map = pinba_map_get(tag_report->results, index_script);
      if (!key_map) {
        free(this_index[0].str.val);
        this_index[0].str.val = nullptr;
        pthread_rwlock_unlock(&tag_report->std.lock);
        DBUG_RETURN(HA_ERR_END_OF_FILE);
      }

      header = (pinba_tag_report_data_header *)pinba_map_get(key_map, index_tag);
      if (!header) {
        free(this_index[0].str.val);
        this_index[0].str.val = nullptr;
        pthread_rwlock_unlock(&tag_report->std.lock);
        DBUG_RETURN(HA_ERR_END_OF_FILE);
      }
    } else if (share->hv_table_type == PINBA_TABLE_TAG_INFO ||
               share->hv_table_type == PINBA_TABLE_TAG2_INFO ||
               share->hv_table_type == PINBA_TABLE_RTAG_INFO ||
               share->hv_table_type == PINBA_TABLE_RTAG2_INFO) {
      header = (pinba_tag_report_data_header *)pinba_map_get(tag_report->results,
                                                             (char *)this_index[0].str.val);
      if (!header) {
        free(this_index[0].str.val);
        this_index[0].str.val = nullptr;
        pthread_rwlock_unlock(&tag_report->std.lock);
        DBUG_RETURN(HA_ERR_END_OF_FILE);
      }

    } else {
      header = (struct pinba_tag_report_data_header *)pinba_map_get(tag_report->results,
                                                                    this_index[0].str.val);
      if (UNLIKELY(!header)) {
        free(this_index[0].str.val);
        this_index[0].str.val = nullptr;
        pthread_rwlock_unlock(&tag_report->std.lock);
        DBUG_RETURN(HA_ERR_END_OF_FILE);
      }
    }

    histogram_data = header->histogram_data;
    results_cnt = header->hit_count;
  }

  old_map = PINBA_TMP_USE_ALL_COLUMNS(table, table->write_set);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* index value */
          (*field)->set_notnull();
          (*field)->store((const char *)this_index[0].str.val, this_index[0].str.len,
                          &my_charset_bin);
          break;
        case 1: /* histogram index */
          (*field)->set_notnull();
          (*field)->store((long)position);
          break;
        case 2: /* time_value */
          (*field)->set_notnull();
          (*field)->store((double)std->histogram_segment * position);
          break;
        case 3: /* count */
          (*field)->set_notnull();
          (*field)->store((long)pinba_lmap_get(histogram_data, position));
          break;
        case 4: /* cnt_percent */
          (*field)->set_notnull();
          value = (size_t)pinba_lmap_get(histogram_data, position);
          if (value > 0) {
            (*field)->store(((float)value / (float)results_cnt) * 100.0);
          } else {
            (*field)->store((float)0);
          }
          break;
        default:
          (*field)->set_null();
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);

  if (share->report_kind == PINBA_BASE_REPORT_KIND) {
    if (report) {
      pthread_rwlock_unlock(&report->std.lock);
    }
  } else if (tag_report) {
    pthread_rwlock_unlock(&tag_report->std.lock);
  }
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::rtag_info_fetch_row(unsigned char *) /* {{{ */
{
  TAG_INFO_FETCH_TOP_BLOCK(rtag_info, rtag);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* tag_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen(index), &my_charset_bin);
          break;
        case 1: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 2: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 3: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 4: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          timeval_to_float(report->time_total));
          break;
        case 5: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 6: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 7: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 8: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 9: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 10: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 11: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 12: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 13: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
          break;
        case 14: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 15: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 16: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 17: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 18: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(18, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::rtag2_info_fetch_row(unsigned char *) /* {{{ */
{
  TAG_INFO_FETCH_TOP_BLOCK(rtag2_info, rtag);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* tag1_value */
          (*field)->set_notnull();
          (*field)->store((const char *)data->tag1_value, strlen((const char *)data->tag1_value),
                          &my_charset_bin);
          break;
        case 1: /* tag2_value */
          (*field)->set_notnull();
          (*field)->store((const char *)data->tag2_value, strlen((const char *)data->tag2_value),
                          &my_charset_bin);
          break;
        case 2: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 3: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 4: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 5: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          timeval_to_float(report->time_total));
          break;
        case 6: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 7: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 8: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 9: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 10: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 11: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 12: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 13: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 14: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
          break;
        case 15: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 16: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 17: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 18: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 19: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(19, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::rtagN_info_fetch_row(unsigned char *) /* {{{ */
{
  TAG_INFO_FETCH_TOP_BLOCK(rtagN_info, rtag);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      if (PINBA_FIELD_INDEX(*field) < report->tags_cnt) { /* tagN_value */
        const char *tag_value =
            (const char *)data->tag_value + PINBA_FIELD_INDEX(*field) * PINBA_TAG_VALUE_SIZE;
        (*field)->set_notnull();
        (*field)->store(tag_value, strlen(tag_value), &my_charset_bin);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt) { /* req_count */
        (*field)->set_notnull();
        (*field)->store((long)data->req_count);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 1) { /* req_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)data->req_count / (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 2) { /* req_time_total */
        (*field)->set_notnull();
        (*field)->store(timeval_to_float(data->req_time_total));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 3) { /* req_time_percent */
        (*field)->set_notnull();
        (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                        timeval_to_float(report->time_total));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 4) { /* req_time_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)timeval_to_float(data->req_time_total) /
                        (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 5) { /* ru_utime_total */
        (*field)->set_notnull();
        (*field)->store(timeval_to_float(data->ru_utime_total));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 6) { /* ru_utime_percent */
        (*field)->set_notnull();
        (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                        (float)timeval_to_float(report->ru_utime_total));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 7) { /* ru_utime_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                        (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 8) { /* ru_stime_total */
        (*field)->set_notnull();
        (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 9) { /* ru_stime_percent */
        (*field)->set_notnull();
        (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                        (float)timeval_to_float(report->ru_stime_total));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 10) { /* ru_stime_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                        (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 11) { /* traffic_total */
        (*field)->set_notnull();
        (*field)->store(data->kbytes_total);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 12) { /* traffic_percent */
        (*field)->set_notnull();
        (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 13) { /* traffic_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 14) { /* memory_footprint_total */
        (*field)->set_notnull();
        (*field)->store(data->memory_footprint);
      } else if (PINBA_FIELD_INDEX(*field) ==
                 report->tags_cnt + 15) { /* memory_footprint_percent */
        (*field)->set_notnull();
        (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 16) { /* req_time_median */
        (*field)->set_notnull();
        (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                              data->req_count / 2));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 17) { /* index_value */
        (*field)->set_notnull();
        (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
      } else {
        REPORT_PERCENTILE_FIELD(report->tags_cnt + 17, data->histogram_data, data->req_count);
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::rtag_report_fetch_row_by_host(unsigned char *, const char *, uint) /* {{{ */
{
  TAG_REPORT_TOP_BLOCK_BY_KEY(rtag_report, rtag, HOSTNAME);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* hostname */
          (*field)->set_notnull();
          (*field)->store((const char *)data->hostname, strlen((const char *)data->hostname),
                          &my_charset_bin);
          break;
        case 1: /* tag_value */
          (*field)->set_notnull();
          (*field)->store((const char *)data->tag_value, strlen((const char *)data->tag_value),
                          &my_charset_bin);
          break;
        case 2: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 3: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 4: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 5: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          timeval_to_float(report->time_total));
          break;
        case 6: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 7: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 8: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 9: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 10: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 11: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 12: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 13: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 14: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
          break;
        case 15: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 16: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 17: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 18: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 19: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(19, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::rtag2_report_fetch_row_by_host(unsigned char *, const char *, uint) /* {{{ */
{
  TAG_REPORT_TOP_BLOCK_BY_KEY(rtag2_report, rtag, HOSTNAME);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* hostname */
          (*field)->set_notnull();
          (*field)->store((const char *)data->hostname, strlen((const char *)data->hostname),
                          &my_charset_bin);
          break;
        case 1: /* tag1_value */
          (*field)->set_notnull();
          (*field)->store((const char *)data->tag1_value, strlen((const char *)data->tag1_value),
                          &my_charset_bin);
          break;
        case 2: /* tag2_value */
          (*field)->set_notnull();
          (*field)->store((const char *)data->tag2_value, strlen((const char *)data->tag2_value),
                          &my_charset_bin);
          break;
        case 3: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 4: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 5: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 6: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          timeval_to_float(report->time_total));
          break;
        case 7: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 8: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 9: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 10: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 11: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 12: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 13: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 14: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 15: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
          break;
        case 16: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 17: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 18: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 19: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 20: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(20, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::rtagN_report_fetch_row_by_host(unsigned char *, const char *, uint) /* {{{ */
{
  TAGN_REPORT_TOP_BLOCK_BY_KEY(rtagN_report, rtag, HOSTNAME);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      if (PINBA_FIELD_INDEX(*field) == 0) { /* hostname */
        (*field)->set_notnull();
        (*field)->store((const char *)data->hostname, strlen((const char *)data->hostname),
                        &my_charset_bin);
      } else if (PINBA_FIELD_INDEX(*field) > 0 &&
                 PINBA_FIELD_INDEX(*field) <= report->tags_cnt) { /* tagN_value */
        const char *tag_value =
            (const char *)data->tag_value + (PINBA_FIELD_INDEX(*field) - 1) * PINBA_TAG_VALUE_SIZE;
        (*field)->set_notnull();
        (*field)->store(tag_value, strlen(tag_value), &my_charset_bin);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 1) { /* req_count */
        (*field)->set_notnull();
        (*field)->store((long)data->req_count);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 2) { /* req_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)data->req_count / (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 3) { /* req_time_total */
        (*field)->set_notnull();
        (*field)->store(timeval_to_float(data->req_time_total));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 4) { /* req_time_percent */
        (*field)->set_notnull();
        (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                        timeval_to_float(report->time_total));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 5) { /* req_time_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)timeval_to_float(data->req_time_total) /
                        (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 6) { /* ru_utime_total */
        (*field)->set_notnull();
        (*field)->store(timeval_to_float(data->ru_utime_total));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 7) { /* ru_utime_percent */
        (*field)->set_notnull();
        (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                        (float)timeval_to_float(report->ru_utime_total));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 8) { /* ru_utime_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                        (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 9) { /* ru_stime_total */
        (*field)->set_notnull();
        (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 10) { /* ru_stime_percent */
        (*field)->set_notnull();
        (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                        (float)timeval_to_float(report->ru_stime_total));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 11) { /* ru_stime_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                        (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 12) { /* traffic_total */
        (*field)->set_notnull();
        (*field)->store(data->kbytes_total);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 13) { /* traffic_percent */
        (*field)->set_notnull();
        (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 14) { /* traffic_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 15) { /* memory_footprint_total */
        (*field)->set_notnull();
        (*field)->store(data->memory_footprint);
      } else if (PINBA_FIELD_INDEX(*field) ==
                 report->tags_cnt + 16) { /* memory_footprint_percent */
        (*field)->set_notnull();
        (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 17) { /* req_time_median */
        (*field)->set_notnull();
        (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                              data->req_count / 2));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 18) { /* index_value */
        (*field)->set_notnull();
        (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
      } else {
        REPORT_PERCENTILE_FIELD(report->tags_cnt + 18, data->histogram_data, data->req_count);
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  free(index);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::rtag_report_fetch_row(unsigned char *) /* {{{ */
{
  TAG_REPORT_TOP_BLOCK(rtag_report, rtag, HOSTNAME);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* hostname */
          (*field)->set_notnull();
          (*field)->store((const char *)data->hostname, strlen((const char *)data->hostname),
                          &my_charset_bin);
          break;
        case 1: /* tag_value */
          (*field)->set_notnull();
          (*field)->store((const char *)data->tag_value, strlen((const char *)data->tag_value),
                          &my_charset_bin);
          break;
        case 2: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 3: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 4: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 5: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          timeval_to_float(report->time_total));
          break;
        case 6: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 7: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 8: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 9: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 10: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 11: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 12: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 13: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 14: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
          break;
        case 15: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 16: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 17: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 18: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 19: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(19, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::rtag2_report_fetch_row(unsigned char *) /* {{{ */
{
  TAG_REPORT_TOP_BLOCK(rtag2_report, rtag, HOSTNAME);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      switch (PINBA_FIELD_INDEX(*field)) {
        case 0: /* hostname */
          (*field)->set_notnull();
          (*field)->store((const char *)data->hostname, strlen((const char *)data->hostname),
                          &my_charset_bin);
          break;
        case 1: /* tag1_value */
          (*field)->set_notnull();
          (*field)->store((const char *)data->tag1_value, strlen((const char *)data->tag1_value),
                          &my_charset_bin);
          break;
        case 2: /* tag2_value */
          (*field)->set_notnull();
          (*field)->store((const char *)data->tag2_value, strlen((const char *)data->tag2_value),
                          &my_charset_bin);
          break;
        case 3: /* req_count */
          (*field)->set_notnull();
          (*field)->store((long)data->req_count);
          break;
        case 4: /* req_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->req_count / (float)report->std.time_interval);
          break;
        case 5: /* req_time_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->req_time_total));
          break;
        case 6: /* req_time_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                          timeval_to_float(report->time_total));
          break;
        case 7: /* req_time_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->req_time_total) /
                          (float)report->std.time_interval);
          break;
        case 8: /* ru_utime_total */
          (*field)->set_notnull();
          (*field)->store(timeval_to_float(data->ru_utime_total));
          break;
        case 9: /* ru_utime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                          (float)timeval_to_float(report->ru_utime_total));
          break;
        case 10: /* ru_utime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                          (float)report->std.time_interval);
          break;
        case 11: /* ru_stime_total */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
          break;
        case 12: /* ru_stime_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                          (float)timeval_to_float(report->ru_stime_total));
          break;
        case 13: /* ru_stime_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                          (float)report->std.time_interval);
          break;
        case 14: /* traffic_total */
          (*field)->set_notnull();
          (*field)->store(data->kbytes_total);
          break;
        case 15: /* traffic_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
          break;
        case 16: /* traffic_per_sec */
          (*field)->set_notnull();
          (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
          break;
        case 17: /* memory_footprint_total */
          (*field)->set_notnull();
          (*field)->store(data->memory_footprint);
          break;
        case 18: /* memory_footprint_percent */
          (*field)->set_notnull();
          (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
          break;
        case 19: /* req_time_median */
          (*field)->set_notnull();
          (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                                data->req_count / 2));
          break;
        case 20: /* index_value */
          (*field)->set_notnull();
          (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
          break;
        default:
          REPORT_PERCENTILE_FIELD(20, data->histogram_data, data->req_count);
          break;
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  DBUG_RETURN(0);
}
/* }}} */

inline int ha_pinba::rtagN_report_fetch_row(unsigned char *) /* {{{ */
{
  TAGN_REPORT_TOP_BLOCK(rtagN_report, rtag, HOSTNAME);

  for (field = table->field; *field; field++) {
    if (bitmap_is_set(table->read_set, PINBA_FIELD_INDEX(*field))) {
      if (PINBA_FIELD_INDEX(*field) == 0) { /* hostname */
        (*field)->set_notnull();
        (*field)->store((const char *)data->hostname, strlen((const char *)data->hostname),
                        &my_charset_bin);
      } else if (PINBA_FIELD_INDEX(*field) > 0 &&
                 PINBA_FIELD_INDEX(*field) <= report->tags_cnt) { /* tagN_value */
        const char *tag_value =
            (const char *)data->tag_value + (PINBA_FIELD_INDEX(*field) - 1) * PINBA_TAG_VALUE_SIZE;
        (*field)->set_notnull();
        (*field)->store(tag_value, strlen(tag_value), &my_charset_bin);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 1) { /* req_count */
        (*field)->set_notnull();
        (*field)->store((long)data->req_count);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 2) { /* req_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)data->req_count / (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 3) { /* req_time_total */
        (*field)->set_notnull();
        (*field)->store(timeval_to_float(data->req_time_total));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 4) { /* req_time_percent */
        (*field)->set_notnull();
        (*field)->store(100.0 * (float)timeval_to_float(data->req_time_total) /
                        timeval_to_float(report->time_total));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 5) { /* req_time_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)timeval_to_float(data->req_time_total) /
                        (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 6) { /* ru_utime_total */
        (*field)->set_notnull();
        (*field)->store(timeval_to_float(data->ru_utime_total));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 7) { /* ru_utime_percent */
        (*field)->set_notnull();
        (*field)->store(100.0 * (float)timeval_to_float(data->ru_utime_total) /
                        (float)timeval_to_float(report->ru_utime_total));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 8) { /* ru_utime_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)timeval_to_float(data->ru_utime_total) /
                        (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 9) { /* ru_stime_total */
        (*field)->set_notnull();
        (*field)->store((float)timeval_to_float(data->ru_stime_total) / (float)data->req_count);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 10) { /* ru_stime_percent */
        (*field)->set_notnull();
        (*field)->store(100.0 * (float)timeval_to_float(data->ru_stime_total) /
                        (float)timeval_to_float(report->ru_stime_total));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 11) { /* ru_stime_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)timeval_to_float(data->ru_stime_total) /
                        (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 12) { /* traffic_total */
        (*field)->set_notnull();
        (*field)->store(data->kbytes_total);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 13) { /* traffic_percent */
        (*field)->set_notnull();
        (*field)->store(100.0 * (float)data->kbytes_total / report->kbytes_total);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 14) { /* traffic_per_sec */
        (*field)->set_notnull();
        (*field)->store((float)data->kbytes_total / (float)report->std.time_interval);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 15) { /* memory_footprint_total */
        (*field)->set_notnull();
        (*field)->store(data->memory_footprint);
      } else if (PINBA_FIELD_INDEX(*field) ==
                 report->tags_cnt + 16) { /* memory_footprint_percent */
        (*field)->set_notnull();
        (*field)->store(100.0 * (float)data->memory_footprint / report->memory_footprint);
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 17) { /* req_time_median */
        (*field)->set_notnull();
        (*field)->store(pinba_histogram_value((pinba_std_report *)report, data->histogram_data,
                                              data->req_count / 2));
      } else if (PINBA_FIELD_INDEX(*field) == report->tags_cnt + 18) { /* index_value */
        (*field)->set_notnull();
        (*field)->store((const char *)index, strlen((char *)index), &my_charset_bin);
      } else {
        REPORT_PERCENTILE_FIELD(report->tags_cnt + 18, data->histogram_data, data->req_count);
      }
    }
  }
  PINBA_TMP_RESTORE_COLUMN_MAP(table->write_set, old_map);
  pthread_rwlock_unlock(&report->std.lock);
  free(index);
  DBUG_RETURN(0);
}
/* }}} */

/* </fetchers> }}} */

void ha_pinba::position(const unsigned char *) /* {{{ */
{
  DBUG_ENTER("ha_pinba::position");
  // Save the actual pool slot, independently of the next scan cursor and pool->out.
  my_store_ptr(ref, ref_length, current_row_position);
  DBUG_VOID_RETURN;
}
/* }}} */

#ifdef MARIADB_BASE_VERSION
int ha_pinba::create(const char *name, TABLE *table_arg, HA_CREATE_INFO *create_info) /* {{{ */
{
  unsigned char type;
  char kind;
  DBUG_ENTER("ha_pinba::create");
  (void)name;
  (void)create_info;
#else
int ha_pinba::create(const char *name, TABLE *table_arg, HA_CREATE_INFO *create_info,
                     dd::Table *table_def) /* {{{ */
{
  unsigned char type;
  char kind;
  DBUG_ENTER("ha_pinba::create");
  (void)name;
  (void)create_info;
  (void)table_def;
#endif

  if (!table_arg->s) {
    DBUG_RETURN(HA_WRONG_CREATE_OPTION);
  }

  type = pinba_get_table_type(table_arg->s->comment.str, table_arg->s->comment.length, &kind);
  if (type == PINBA_TABLE_UNKNOWN) {
    DBUG_RETURN(HA_WRONG_CREATE_OPTION);
  }

  if (pinba_parse_params(table_arg, type, nullptr) < 0) {
    DBUG_RETURN(HA_WRONG_CREATE_OPTION);
  }

  DBUG_RETURN(0);
}
/* }}} */

int ha_pinba::delete_all_rows() /* {{{ */
{
  DBUG_ENTER("ha_example::delete_all_rows");

  switch (share->table_type) {
    case PINBA_TABLE_REQUEST:
      /* we only support 'delete from request' */
      break;
    default:
      DBUG_RETURN(HA_ERR_WRONG_COMMAND);
  }

  pthread_rwlock_wrlock(&D->collector_lock);
  /* destroy & reinitialize the request pool */
  pinba_pool_destroy(&D->request_pool);
  pinba_pool_init(&D->request_pool, D->request_pool.size, D->request_pool.element_size, 0, 0,
                  D->request_pool.dtor, (char *)"request pool");
  pthread_rwlock_unlock(&D->collector_lock);

  DBUG_RETURN(0);
}
/* }}} */

#define HANDLE_REPORT(__id__)                          \
  {                                                    \
    pinba_report *report;                              \
                                                       \
    pthread_rwlock_rdlock(&D->base_reports_lock);      \
    report = pinba_get_report(share);                  \
                                                       \
    if (!report) {                                     \
      pthread_rwlock_unlock(&D->base_reports_lock);    \
      pthread_rwlock_rdlock(&D->collector_lock);       \
      pthread_rwlock_wrlock(&D->base_reports_lock);    \
      report = pinba_regenerate_report##__id__(share); \
      pthread_rwlock_unlock(&D->base_reports_lock);    \
      pthread_rwlock_unlock(&D->collector_lock);       \
      pthread_rwlock_rdlock(&D->base_reports_lock);    \
    }                                                  \
                                                       \
    stats.records = 0;                                 \
    if (report) {                                      \
      pthread_rwlock_rdlock(&report->std.lock);        \
      stats.records = report->std.results_cnt;         \
      pthread_rwlock_unlock(&report->std.lock);        \
    }                                                  \
    pthread_rwlock_unlock(&D->base_reports_lock);      \
  }

#define HANDLE_TAG_REPORT(__lc_name__)                \
  {                                                   \
    pinba_tag_report *report;                         \
    pthread_rwlock_rdlock(&D->tag_reports_lock);      \
    report = pinba_get_tag_report(share);             \
                                                      \
    if (!report) {                                    \
      pthread_rwlock_unlock(&D->tag_reports_lock);    \
      pthread_rwlock_rdlock(&D->collector_lock);      \
      pthread_rwlock_wrlock(&D->tag_reports_lock);    \
      report = pinba_regenerate_##__lc_name__(share); \
      pthread_rwlock_unlock(&D->tag_reports_lock);    \
      pthread_rwlock_unlock(&D->collector_lock);      \
      pthread_rwlock_rdlock(&D->tag_reports_lock);    \
    }                                                 \
                                                      \
    stats.records = 0;                                \
    if (report) {                                     \
      pthread_rwlock_rdlock(&report->std.lock);       \
      stats.records = report->std.results_cnt;        \
      pthread_rwlock_unlock(&report->std.lock);       \
    }                                                 \
    pthread_rwlock_unlock(&D->tag_reports_lock);      \
  }

#define HANDLE_RTAG_REPORT(__lc_name__)               \
  {                                                   \
    pinba_rtag_report *report;                        \
    pthread_rwlock_rdlock(&D->rtag_reports_lock);     \
    report = pinba_get_rtag_report(share);            \
                                                      \
    if (!report) {                                    \
      pthread_rwlock_unlock(&D->rtag_reports_lock);   \
      pthread_rwlock_rdlock(&D->collector_lock);      \
      pthread_rwlock_wrlock(&D->rtag_reports_lock);   \
      report = pinba_regenerate_##__lc_name__(share); \
      pthread_rwlock_unlock(&D->rtag_reports_lock);   \
      pthread_rwlock_unlock(&D->collector_lock);      \
      pthread_rwlock_rdlock(&D->rtag_reports_lock);   \
    }                                                 \
                                                      \
    stats.records = 0;                                \
    if (report) {                                     \
      pthread_rwlock_rdlock(&report->std.lock);       \
      stats.records = report->std.results_cnt;        \
      pthread_rwlock_unlock(&report->std.lock);       \
    }                                                 \
    pthread_rwlock_unlock(&D->rtag_reports_lock);     \
  }

int ha_pinba::info(uint) /* {{{ */
{
  pinba_pool *p = &D->request_pool;
  int type;

  DBUG_ENTER("ha_pinba::info");

  type = share->table_type;
  if (type == PINBA_TABLE_HISTOGRAM_VIEW) {
    /* substitute with the real type in order to regenerate the report if needed */
    type = share->hv_table_type;
  }

  switch (type) {
    case PINBA_TABLE_REQUEST:
      pthread_rwlock_rdlock(&D->collector_lock);
      stats.records = pinba_pool_num_records(p);
      pthread_rwlock_unlock(&D->collector_lock);
      break;
    case PINBA_TABLE_TIMER:
      pthread_rwlock_rdlock(&D->collector_lock);
      stats.records = pinba_pool_num_records(&D->timer_pool);
      pthread_rwlock_unlock(&D->collector_lock);
      break;
    case PINBA_TABLE_TAG:
      pthread_rwlock_rdlock(&D->collector_lock);
      pthread_rwlock_rdlock(&D->words_lock);
      stats.records = pinba_lmap_count(D->tag.table);
      pthread_rwlock_unlock(&D->words_lock);
      pthread_rwlock_unlock(&D->collector_lock);
      break;
    case PINBA_TABLE_TIMERTAG:
      pthread_rwlock_rdlock(&D->collector_lock);
      stats.records = D->timertags_cnt;
      pthread_rwlock_unlock(&D->collector_lock);
      break;
    case PINBA_TABLE_HISTOGRAM_VIEW:
      stats.records = D->settings.histogram_size;
      break;
    case PINBA_TABLE_REPORT_INFO: {
      pinba_report *report;

      pthread_rwlock_rdlock(&D->base_reports_lock);
      report = pinba_get_report(share);
      pthread_rwlock_unlock(&D->base_reports_lock);

      if (!report) {
        pthread_rwlock_rdlock(&D->collector_lock);
        pthread_rwlock_wrlock(&D->base_reports_lock);
        report = pinba_regenerate_report_info(share);
        pthread_rwlock_unlock(&D->base_reports_lock);
        pthread_rwlock_unlock(&D->collector_lock);
      }

      stats.records = 0;
      if (report) {
        stats.records = 1;
      }
    } break;
    case PINBA_TABLE_REPORT1:
      HANDLE_REPORT(1);
      break;
    case PINBA_TABLE_REPORT2:
      HANDLE_REPORT(2);
      break;
    case PINBA_TABLE_REPORT3:
      HANDLE_REPORT(3);
      break;
    case PINBA_TABLE_REPORT4:
      HANDLE_REPORT(4);
      break;
    case PINBA_TABLE_REPORT5:
      HANDLE_REPORT(5);
      break;
    case PINBA_TABLE_REPORT6:
      HANDLE_REPORT(6);
      break;
    case PINBA_TABLE_REPORT7:
      HANDLE_REPORT(7);
      break;
    case PINBA_TABLE_REPORT8:
      HANDLE_REPORT(8);
      break;
    case PINBA_TABLE_REPORT9:
      HANDLE_REPORT(9);
      break;
    case PINBA_TABLE_REPORT10:
      HANDLE_REPORT(10);
      break;
    case PINBA_TABLE_REPORT11:
      HANDLE_REPORT(11);
      break;
    case PINBA_TABLE_REPORT12:
      HANDLE_REPORT(12);
      break;
    case PINBA_TABLE_REPORT13:
      HANDLE_REPORT(13);
      break;
    case PINBA_TABLE_REPORT14:
      HANDLE_REPORT(14);
      break;
    case PINBA_TABLE_REPORT15:
      HANDLE_REPORT(15);
      break;
    case PINBA_TABLE_REPORT16:
      HANDLE_REPORT(16);
      break;
    case PINBA_TABLE_REPORT17:
      HANDLE_REPORT(17);
      break;
    case PINBA_TABLE_REPORT18:
      HANDLE_REPORT(18);
      break;
    case PINBA_TABLE_TAG_INFO:
      HANDLE_TAG_REPORT(tag_info);
      break;
    case PINBA_TABLE_TAG2_INFO:
      HANDLE_TAG_REPORT(tag2_info);
      break;
    case PINBA_TABLE_TAG_REPORT:
      HANDLE_TAG_REPORT(tag_report);
      break;
    case PINBA_TABLE_TAG2_REPORT:
      HANDLE_TAG_REPORT(tag2_report);
      break;
    case PINBA_TABLE_TAG_REPORT2:
      HANDLE_TAG_REPORT(tag_report2);
      break;
    case PINBA_TABLE_TAG2_REPORT2:
      HANDLE_TAG_REPORT(tag2_report2);
      break;
    case PINBA_TABLE_TAGN_INFO:
      HANDLE_TAG_REPORT(tagN_info);
      break;
    case PINBA_TABLE_TAGN_REPORT:
      HANDLE_TAG_REPORT(tagN_report);
      break;
    case PINBA_TABLE_TAGN_REPORT2:
      HANDLE_TAG_REPORT(tagN_report2);
      break;
    case PINBA_TABLE_RTAG_INFO:
      HANDLE_RTAG_REPORT(rtag_info);
      break;
    case PINBA_TABLE_RTAG2_INFO:
      HANDLE_RTAG_REPORT(rtag2_info);
      break;
    case PINBA_TABLE_RTAGN_INFO:
      HANDLE_RTAG_REPORT(rtagN_info);
      break;
    case PINBA_TABLE_RTAG_REPORT:
      HANDLE_RTAG_REPORT(rtag_report);
      break;
    case PINBA_TABLE_RTAG2_REPORT:
      HANDLE_RTAG_REPORT(rtag2_report);
      break;
    case PINBA_TABLE_RTAGN_REPORT:
      HANDLE_RTAG_REPORT(rtagN_report);
      break;
    default:
      stats.records = 2; /* dummy */
      break;
  }

  if (share->table_type == PINBA_TABLE_HISTOGRAM_VIEW) {
    stats.records = D->settings.histogram_size;
  }
  DBUG_RETURN(0);
}
/* }}} */

THR_LOCK_DATA **ha_pinba::store_lock(THD *, THR_LOCK_DATA **to,
                                     enum thr_lock_type lock_type) /* {{{ */
{
  if (lock_type != TL_IGNORE && lock.type == TL_UNLOCK) {
    lock.type = lock_type;
  }
  *to++ = &lock;
  return to;
}
/* }}} */

/* conf variables {{{ */

static MYSQL_SYSVAR_INT(port, port_var, PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                        "UDP port to listen at", nullptr, nullptr, 30002, 0, 65536, 0);

static MYSQL_SYSVAR_STR(address, address_var, PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                        "IP address to listen at (leave it empty if you want to listen at any IP)",
                        nullptr, nullptr, nullptr);

static MYSQL_SYSVAR_INT(data_pool_size, data_pool_size_var,
                        PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY, "Raw socket data pool size",
                        nullptr, nullptr, 0, 0, INT_MAX, 0);

static MYSQL_SYSVAR_INT(temp_pool_size, temp_pool_size_var,
                        PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY, "Temporary pool size", nullptr,
                        nullptr, 10000, 10, INT_MAX, 0);

static MYSQL_SYSVAR_INT(temp_pool_size_limit, temp_pool_size_limit_var,
                        PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY, "Temporary pool size limit",
                        nullptr, nullptr, 0, 1000, INT_MAX, 0);

static MYSQL_SYSVAR_INT(timer_pool_size, timer_pool_size_var,
                        PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY, "Timer pool size", nullptr,
                        nullptr, 100000, 10, INT_MAX, 0);

static MYSQL_SYSVAR_INT(request_pool_size, request_pool_size_var,
                        PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY, "Request pool size", nullptr,
                        nullptr, 1000000, 10, INT_MAX, 0);

static MYSQL_SYSVAR_INT(stats_history, stats_history_var, PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                        "Request stats history (seconds)", nullptr, nullptr, 900, /* 15 * 60 sec */
                        1, INT_MAX, 0);

static MYSQL_SYSVAR_INT(stats_gathering_period, stats_gathering_period_var,
                        PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                        "Request stats gathering period (microseconds)", nullptr, nullptr, 10000,
                        10, INT_MAX, 0);

static MYSQL_SYSVAR_INT(cpu_start, cpu_start_var, PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                        "Set CPU affinity offset", nullptr, nullptr, 0, 0, INT_MAX, 0);

static MYSQL_SYSVAR_INT(histogram_max_time, histogram_max_time_var,
                        PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                        "Set max time value for median computation", nullptr, nullptr, 10, 1,
                        INT_MAX, 0);

static MYSQL_SYSVAR_INT(histogram_size, histogram_size_var,
                        PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                        "Set number of items in histogram array", nullptr, nullptr, 1024, 1,
                        INT_MAX, 0);

static MYSQL_SYSVAR_INT(data_job_size, data_job_size_var, PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                        "Set the number of packets in the queue to start processing", nullptr,
                        nullptr, 2048, 1, INT_MAX, 0);

static MYSQL_SYSVAR_UINT(log_level, log_level_var, PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                         "Set log level", nullptr, nullptr, P_ERROR | P_WARNING | P_NOTICE, 0,
                         INT_MAX, 0);

static MYSQL_SYSVAR_ULONGLONG(ingest_dictionary_words_limit, ingest_dictionary_words_limit_var,
                              PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                              "UDP admission limit; zero means unlimited", nullptr, nullptr, 0, 0,
                              ULLONG_MAX, 0);
static MYSQL_SYSVAR_ULONGLONG(ingest_dictionary_bytes_limit, ingest_dictionary_bytes_limit_var,
                              PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                              "UDP admission limit; zero means unlimited", nullptr, nullptr, 0, 0,
                              ULLONG_MAX, 0);
static MYSQL_SYSVAR_ULONGLONG(tag_names_limit, tag_names_limit_var,
                              PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                              "UDP admission limit; zero means unlimited", nullptr, nullptr, 0, 0,
                              ULLONG_MAX, 0);
static MYSQL_SYSVAR_BOOL(tag_gc_enabled, tag_gc_enabled_var,
                         PLUGIN_VAR_OPCMDARG | PLUGIN_VAR_READONLY,
                         "Collect unowned tag descriptors (opt-in)", nullptr, nullptr, false);

static SYS_VAR *system_variables[] = {MYSQL_SYSVAR(port),
                                      MYSQL_SYSVAR(ingest_dictionary_words_limit),
                                      MYSQL_SYSVAR(ingest_dictionary_bytes_limit),
                                      MYSQL_SYSVAR(tag_names_limit),
                                      MYSQL_SYSVAR(tag_gc_enabled),

                                      MYSQL_SYSVAR(address),
                                      MYSQL_SYSVAR(data_pool_size),
                                      MYSQL_SYSVAR(timer_pool_size),
                                      MYSQL_SYSVAR(temp_pool_size),
                                      MYSQL_SYSVAR(temp_pool_size_limit),
                                      MYSQL_SYSVAR(request_pool_size),
                                      MYSQL_SYSVAR(stats_history),
                                      MYSQL_SYSVAR(stats_gathering_period),
                                      MYSQL_SYSVAR(cpu_start),
                                      MYSQL_SYSVAR(histogram_max_time),
                                      MYSQL_SYSVAR(histogram_size),
                                      MYSQL_SYSVAR(data_job_size),
                                      MYSQL_SYSVAR(log_level),
                                      nullptr};
/* }}} */

struct st_mysql_storage_engine pinba_storage_engine = {MYSQL_HANDLERTON_INTERFACE_VERSION};

template <pinba_metric metric>
#ifdef MARIADB_BASE_VERSION
static int pinba_show_metric(MYSQL_THD, SHOW_VAR *variable, void *buffer, system_status_var *,
                             enum enum_var_type)
#else
static int pinba_show_metric(MYSQL_THD, SHOW_VAR *variable, char *buffer)
#endif
{
  const uint64_t value = pinba_metric_value(metric);
  memcpy(buffer, &value, sizeof(value));
  variable->type = SHOW_LONGLONG;
  variable->value = static_cast<char *>(buffer);
  return 0;
}

#ifdef MARIADB_BASE_VERSION
#define PINBA_STATUS_ENTRY(id, name) \
  {"Pinba_" #name, reinterpret_cast<char *>(pinba_show_metric<pinba_metric::id>), SHOW_FUNC},
static SHOW_VAR pinba_status_vars[] = {
    {"Pinba_engine_version", (char *)PINBA_ENGINE_VERSION, SHOW_CHAR},
    PINBA_RUNTIME_METRICS(PINBA_STATUS_ENTRY){NullS, NullS, SHOW_LONG}};
#else
#define PINBA_STATUS_ENTRY(id, name)                                                         \
  {"Pinba_" #name, reinterpret_cast<char *>(pinba_show_metric<pinba_metric::id>), SHOW_FUNC, \
   SHOW_SCOPE_GLOBAL},
static SHOW_VAR pinba_status_vars[] = {
    {"Pinba_engine_version", (char *)PINBA_ENGINE_VERSION, SHOW_CHAR, SHOW_SCOPE_GLOBAL},
    PINBA_RUNTIME_METRICS(PINBA_STATUS_ENTRY){NullS, NullS, SHOW_LONG, SHOW_SCOPE_GLOBAL}};
#endif
#undef PINBA_STATUS_ENTRY

#ifdef MARIADB_BASE_VERSION
maria_declare_plugin(pinba) /* {{{ */
    {
        MYSQL_STORAGE_ENGINE_PLUGIN,
        &pinba_storage_engine,
        "PINBA",
        "Antony Dovgal",
        "Pinba engine",
        PLUGIN_LICENSE_GPL,
        pinba_engine_init,             /* Plugin Init */
        pinba_engine_shutdown,         /* Plugin Deinit (no check_uninstall in MariaDB) */
        0x0101,                        /* VERSION 1.1.0 */
        pinba_status_vars,             /* status variables */
        system_variables,              /* system variables */
        PINBA_ENGINE_VERSION,          /* version as a string */
        MariaDB_PLUGIN_MATURITY_STABLE /* maturity */
    } maria_declare_plugin_end;
#else
mysql_declare_plugin(pinba) /* {{{ */
    {
        MYSQL_STORAGE_ENGINE_PLUGIN,
        &pinba_storage_engine,
        "PINBA",
        "Antony Dovgal",
        "Pinba engine",
        PLUGIN_LICENSE_GPL,
        pinba_engine_init,            /* Plugin Init */
        pinba_engine_check_uninstall, /* Plugin Check uninstall */
        pinba_engine_shutdown,        /* Plugin Deinit */
        0x0101,                       /* VERSION 1.1.0 */
        pinba_status_vars,            /* status variables                */
        system_variables,             /* system variables                */
        nullptr,                      /* config options                  */
        0                             /* flags                           */
    } mysql_declare_plugin_end;
#endif
/* }}} */

/*
 * vim600: sw=4 ts=4 fdm=marker
 */

void ha_pinba::pin_tag_cursor(pinba_tag *tag) {
  if (!D->settings.tag_gc_enabled || tag == tag_cursor) return;
  if (tag) tag->cursor_references.fetch_add(1, std::memory_order_relaxed);
  release_tag_cursor();
  tag_cursor = tag;
}

void ha_pinba::release_tag_cursor() {
  if (tag_cursor) {
    tag_cursor->cursor_references.fetch_sub(1, std::memory_order_release);
    tag_cursor = nullptr;
  }
}
