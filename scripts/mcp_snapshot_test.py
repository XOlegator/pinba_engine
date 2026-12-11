#!/usr/bin/env python3
"""Verify request and timer-tag snapshots on a disposable Pinba collector.

Create extended request and timertag tables as documented before running this test.
The MySQL user, socket and collector address are passed as command line options.
"""

import argparse
import socket
import subprocess
import time
import uuid

from send_pinba_packet import F_HOSTNAME, F_SCRIPT_NAME, F_SERVER_NAME, _string, build_request


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mysql-client", default="mariadb")
    parser.add_argument("--mysql-option", action="append", default=[])
    parser.add_argument("--database", default="pinba")
    parser.add_argument("--udp-host", default="127.0.0.1")
    parser.add_argument("--udp-port", type=int, default=30002)
    args = parser.parse_args()
    command = [args.mysql_client, *args.mysql_option, "--batch", "--skip-column-names", args.database]

    def query(sql):
        output = subprocess.check_output([*command, "-e", sql], text=True)
        return [line.split("\t") for line in output.splitlines()]

    marker = "mcp-" + uuid.uuid4().hex[:12]
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender:
        for index in range(8):
            packet = build_request(index) + b"".join([
                _string(F_SERVER_NAME, marker),
                _string(F_HOSTNAME, marker),
                _string(F_SCRIPT_NAME, f"/mcp/{index}"),
            ])
            sender.sendto(packet, (args.udp_host, args.udp_port))
            time.sleep(0.003)

    deadline = time.monotonic() + 5
    while True:
        requests = query(f"SELECT id, generation, instance FROM mcp_request WHERE server_name = '{marker}'")
        if len(requests) == 8:
            break
        if time.monotonic() >= deadline:
            raise RuntimeError(f"expected 8 requests, got {len(requests)}")
        time.sleep(0.05)

    identities = {(row[0], row[1], row[2]) for row in requests}
    if len(identities) != 8 or any(len(row[2]) != 32 for row in requests):
        raise AssertionError(f"invalid request identities: {requests}")
    tags = query(
        "SELECT request_id, generation, instance, server_name, hostname, tag_name, value, timer_value, hit_count, tag_count "
        f"FROM mcp_timertag WHERE server_name = '{marker}'"
    )
    if len(tags) != 16:
        raise AssertionError(f"expected 16 timer tags, got {len(tags)}")
    for row in tags:
        if tuple(row[:3]) not in identities or row[3:5] != [marker, marker]:
            raise AssertionError(f"timer tag owner mismatch: {row}")
        if row[5] not in ("group", "op") or not row[6] or float(row[7]) <= 0 or int(row[8]) <= 0 or int(row[9]) != 2:
            raise AssertionError(f"invalid timer tag: {row}")
    print("PASS: request identity, timer ownership, values and tags")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
