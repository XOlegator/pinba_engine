#!/usr/bin/env python3
"""Exercise PINBA table share allocation and release on a disposable server."""

import argparse
import subprocess
import uuid


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mysql-client', default='mysql')
    parser.add_argument('--mysql-option', action='append', default=[])
    parser.add_argument('--database', default='pinba')
    args = parser.parse_args()
    client = [args.mysql_client, *args.mysql_option, '--batch', '--skip-column-names', args.database]
    prefix = '_share_alloc_' + uuid.uuid4().hex[:12]
    for index in range(10):
        name = f'{prefix}_{index}'
        sql = (f"CREATE TABLE `{name}` (req_count INT) ENGINE=PINBA COMMENT='info'; "
               f'SELECT * FROM `{name}`; FLUSH TABLES `{name}`; '
               f'SELECT * FROM `{name}`; DROP TABLE `{name}`; SELECT 1;')
        subprocess.run(client, input=sql, text=True, check=True, timeout=20,
                       stdout=subprocess.DEVNULL)
    print('PASS: repeated PINBA share close, reopen and drop')


if __name__ == '__main__':
    main()
