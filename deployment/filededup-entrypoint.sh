#!/bin/sh
set -eu

if [ "$#" -eq 0 ]; then
  set -- filededup --help
fi

# All Compose jobs share this bind-mounted lock. Keep the descriptor open across
# exec so the lock remains held until the actual tool exits or is terminated.
if [ -d /state ] && [ -w /state ]; then
  exec 9>/state/.filededup-operation.lock
  flock -x 9
fi

exec "$@"
