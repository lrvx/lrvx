#!/usr/bin/env bash
# apt-get update + install for CI jobs, with a hard time limit per attempt
# and retries.
#
# A bare `apt-get update` has no outer bound. When a mirror stalls
# mid-download apt's own Acquire timeout (120 s by default) does not always
# fire, and the step then sits until the job's timeout-minutes kills it: a
# job that normally takes two minutes burned thirty and turned main red with
# no code involved. `timeout` bounds each attempt from outside whatever the
# cause, and a fresh attempt gets a fresh connection.
#
# Usage: scripts/ci-apt-install.sh [apt-get install options] package...
#   CI_APT_UPDATE_TIMEOUT  seconds per `apt-get update` attempt (default 90;
#                          a healthy one takes about ten)
#   CI_APT_TIMEOUT         seconds per attempt to download the packages, and per
#                          attempt to install them (default 300)
#   CI_APT_ATTEMPTS        attempts per command (default 3)
#   CI_APT_RETRY_PAUSE     seconds between attempts (default 10)
set -uo pipefail

if [[ $# -eq 0 ]]; then
  echo "usage: $0 [apt-get install options] package..." >&2
  exit 2
fi

update_limit="${CI_APT_UPDATE_TIMEOUT:-90}"
install_limit="${CI_APT_TIMEOUT:-300}"
attempts="${CI_APT_ATTEMPTS:-3}"
pause="${CI_APT_RETRY_PAUSE:-10}"

# timeout runs under sudo so it can signal apt, which runs as root; it signals
# its whole process group, so apt's download helpers go with it. dpkg does too,
# but only with Dpkg::Use-Pty=0: by default apt starts it in a session of its
# own, where it can outlive apt and keep the package database locked.
# DEBIAN_FRONTEND is set inside the sudo command: sudo may reset the caller's
# environment.
bounded() {
  local limit="$1"
  shift
  sudo env DEBIAN_FRONTEND=noninteractive timeout --kill-after=15 "$limit" "$@"
}

# retry NAME LIMIT RECOVER COMMAND...: RECOVER runs between two attempts.
retry() {
  local what="$1" limit="$2" recover="$3" attempt status
  shift 3
  for ((attempt = 1; attempt <= attempts; attempt++)); do
    bounded "$limit" "$@"
    status=$?
    [[ $status -eq 0 ]] && return 0
    if [[ $status -eq 124 || $status -eq 137 ]]; then
      echo "::warning::$what timed out after ${limit}s (attempt $attempt of $attempts)"
    else
      echo "::warning::$what exited $status (attempt $attempt of $attempts)"
    fi
    if ((attempt < attempts)); then
      sleep "$pause"
      "$recover"
    fi
  done
  echo "::error::$what failed after $attempts attempts"
  exit 1
}

# A fetch that 404s means the index went stale under us; refresh it once before
# trying again. Its failure is not fatal, the download decides.
refresh_index() {
  bounded "$update_limit" apt-get update || true
}

# An install killed mid-flight leaves dpkg half-configured, and the next apt-get
# refuses to run until that is finished. Two things are left after it: a package
# cut off while it was being unpacked, which apt unpacks again only when told to
# by name, and packages whose dependencies were not unpacked yet.
repair_dpkg() {
  local cut
  bounded 120 dpkg --configure -a || true
  mapfile -t cut < <(dpkg-query -W -f='${db:Status-Eflag} ${binary:Package}\n' | sed -n 's/^reinstreq //p')
  bounded "$install_limit" apt-get install --fix-broken --reinstall -y \
    -o Dpkg::Use-Pty=0 -o APT::Install-Recommends=false "${cut[@]}" || true
}

retry "apt-get update" "$update_limit" true apt-get update

# The download is what a slow mirror drags out. On its own it can be killed
# without touching dpkg, and the next attempt resumes where it stopped.
retry "apt-get install --download-only" "$install_limit" refresh_index \
  apt-get install --download-only -y "$@"

retry "apt-get install" "$install_limit" repair_dpkg \
  apt-get install -y -o Dpkg::Use-Pty=0 "$@"
