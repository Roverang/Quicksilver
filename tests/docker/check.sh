#!/usr/bin/env bash
# Checks the image and both Compose configurations, including recovery after SIGKILL.
# Uses its own project name and port, and removes only its own containers and volume.
set -euo pipefail
cd "$(dirname "$0")/../.."

export COMPOSE_PROJECT_NAME=quicksilver-check QUICKSILVER_PORT="${QUICKSILVER_PORT:-16379}"
files=(-f compose.yaml)
dc() { docker compose "${files[@]}" "$@"; }
cli() { dc run --rm -T cli "$@" </dev/null 2>/dev/null; }

cleanup() {
  status=$?
  files=(-f compose.yaml -f compose.persistent.yaml)
  [ $status -eq 0 ] || dc logs quicksilver || true
  dc down -v >/dev/null 2>&1 || true
  exit $status
}
trap cleanup EXIT

expect() {  # expect DESCRIPTION EXPECTED ACTUAL
  if [ "$2" != "$3" ]; then
    echo "FAILED $1: expected '$2', got '$3'"
    exit 1
  fi
  echo "ok     $1"
}

wait_ready() {
  for _ in $(seq 20); do
    [ "$(cli PING)" = PONG ] && return
    sleep 0.5
  done
  echo "FAILED the server does not answer"
  exit 1
}

echo "== Ephemeral"
dc build quicksilver
dc up -d quicksilver
wait_ready
id=$(dc ps -q quicksilver)
expect "published on loopback only" "127.0.0.1:$QUICKSILVER_PORT" "$(dc port quicksilver 6379)"
expect "runs unprivileged" nonroot "$(docker inspect -f '{{.Config.User}}' "$id" | sed 's/^65532$/nonroot/')"
exec 3<>"/dev/tcp/127.0.0.1/$QUICKSILVER_PORT"
printf '*1\r\n$4\r\nPING\r\n' >&3
read -r -t 5 reply <&3
exec 3>&-
expect "raw RESP2 from the host" $'+PONG\r' "$reply"
expect "SET" OK "$(cli SET greeting 'hello world')"
expect "GET" "hello world" "$(cli GET greeting)"
expect "SET with EX" OK "$(cli SET session abc EX 100)"
ttl=$(cli TTL session)
expect "TTL" yes "$([ "$ttl" -gt 0 ] && [ "$ttl" -le 100 ] && echo yes || echo "$ttl")"
expect "DEL" 1 "$(cli DEL greeting)"
expect "GET of a deleted key" "" "$(cli GET greeting)"
expect "memory limit" "maxmemory:104857600" "$(cli INFO memory | tr -d '\r' | grep '^maxmemory:')"
dc stop quicksilver
expect "SIGTERM stops it cleanly" 0 "$(docker inspect -f '{{.State.ExitCode}}' "$id")"
dc start quicksilver
wait_ready
expect "data is gone after a restart" "" "$(cli GET session)"
dc down

echo "== Persistent"
files+=(-f compose.persistent.yaml)
dc up -d quicksilver
wait_ready
expect "SET" OK "$(cli SET durable yes)"
expect "SET with EX" OK "$(cli SET session abc EX 1000)"
expect "SET" OK "$(cli SET deleted x)"
expect "DEL" 1 "$(cli DEL deleted)"
id=$(dc ps -q quicksilver)
dc kill quicksilver
expect "killed by SIGKILL" 137 "$(docker inspect -f '{{.State.ExitCode}}' "$id")"
dc up -d quicksilver
wait_ready
dc logs quicksilver | grep 'recovered 2 keys from 4 operations'
expect "data survives SIGKILL" yes "$(cli GET durable)"
expect "deleted key stays gone" "" "$(cli GET deleted)"
dc down
dc up -d quicksilver
wait_ready
expect "data survives a new container" yes "$(cli GET durable)"
ttl=$(cli TTL session)
expect "expiration survives" yes "$([ "$ttl" -gt 0 ] && [ "$ttl" -le 1000 ] && echo yes || echo "$ttl")"

echo "All container checks passed. Image size: $(docker image inspect -f '{{.Size}}' quicksilver) bytes"
