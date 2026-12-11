CREATE TABLE IF NOT EXISTS mcp_request (
  id int NOT NULL DEFAULT 0, hostname varchar(64), req_count int, server_name varchar(64),
  script_name varchar(128), doc_size float, mem_peak_usage float, req_time float,
  ru_utime float, ru_stime float, timers_cnt int, status int, memory_footprint float,
  `schema` varchar(16), tags_cnt int, tags varchar(1024), `timestamp` int,
  generation bigint unsigned, instance char(32), PRIMARY KEY (id)
) ENGINE=PINBA DEFAULT CHARSET=latin1 COMMENT='request';

CREATE TABLE IF NOT EXISTS mcp_timertag (
  timer_id int NOT NULL, tag_id int NOT NULL, value varchar(64), request_id bigint unsigned,
  generation bigint unsigned, server_name varchar(64), hostname varchar(64), `timestamp` int,
  timer_value float, hit_count int, tag_name varchar(255), instance char(32), ru_utime float,
  ru_stime float, tag_count int, KEY (timer_id)
) ENGINE=PINBA DEFAULT CHARSET=latin1 COMMENT='timertag';
