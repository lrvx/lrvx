#!/usr/bin/env bash
# Tests for scripts/ci-apt-install.sh with fake sudo, apt-get and dpkg on PATH.
# The real `timeout` is used, so the hang case is a real kill.
set -uo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/bin"

cat > "$work/bin/sudo" <<'FAKE'
#!/usr/bin/env bash
exec "$@"
FAKE

cat > "$work/bin/env" <<'FAKE'
#!/usr/bin/env bash
# Records the variables sudo was asked to set, then runs the command.
while [[ "$1" == *=* ]]; do
  echo "env $1" >> "$FAKE_LOG"
  export "$1"
  shift
done
exec "$@"
FAKE

# apt-get: logs its arguments, then acts on the plan for this sub-command.
# A plan is one word per call: ok, fail, slow (2 seconds), or hang. `install --download-only` and
# `install --fix-broken` have plans of their own, called download and fix.
cat > "$work/bin/apt-get" <<'FAKE'
#!/usr/bin/env bash
echo "apt-get $*" >> "$FAKE_LOG"
[[ -f "$CI_APT_MIRRORS" ]] && echo "$1 from $(head -n 1 "$CI_APT_MIRRORS" | cut -f 1)" >> "$FAKE_DIR/mirrors.log"
sub="$1"
[[ " $* " == *" --download-only "* ]] && sub=download
[[ " $* " == *" --fix-broken "* ]] && sub=fix
plan_file="$FAKE_DIR/plan.$sub"
action="$(head -n 1 "$plan_file" 2>/dev/null || echo ok)"
[[ -f "$plan_file" ]] && sed -i.bak '1d' "$plan_file"
case "$action" in
  hang) sleep 60 ;;
  slow) sleep 2 ;;
  fail) exit 100 ;;
  *) exit 0 ;;
esac
FAKE

cat > "$work/bin/dpkg" <<'FAKE'
#!/usr/bin/env bash
echo "dpkg $*" >> "$FAKE_LOG"
FAKE

# dpkg-query: one package in good order, and the ones a test wants cut off.
cat > "$work/bin/dpkg-query" <<'FAKE'
#!/usr/bin/env bash
echo "ok bash"
for package in ${FAKE_CUT:-}; do echo "reinstreq $package"; done
FAKE
chmod +x "$work/bin/"*

export PATH="$work/bin:$PATH"
export FAKE_DIR="$work" FAKE_LOG="$work/log"
export CI_APT_FIRST_TIMEOUT=1 CI_APT_TIMEOUT=1 CI_APT_UPDATE_TIMEOUT=1 CI_APT_RETRY_PAUSE=0
export CI_APT_MIRRORS="$work/apt-mirrors.txt"

download="apt-get install --download-only -y"
install="apt-get install -y -o Dpkg::Use-Pty=0"
repair="dpkg --configure -a apt-get install --fix-broken --reinstall -y -o Dpkg::Use-Pty=0 -o APT::Install-Recommends=false"

failed=0
check() {
  if [[ "$1" == "$2" ]]; then
    echo "ok   $3"
  else
    echo "FAIL $3"
    echo "  want: $2"
    echo "  got:  $1"
    failed=1
  fi
}

run() {
  : > "$FAKE_LOG"
  rm -f "$work"/plan.*
  local sub
  for sub in update download install fix; do
    local var="PLAN_$sub"
    [[ -n "${!var:-}" ]] && printf '%s\n' ${!var} > "$work/plan.$sub"
  done
  "$here/ci-apt-install.sh" "$@" > "$work/out" 2>&1
  status=$?
}

run --no-install-recommends cmake ninja-build
check "$status" 0 "clean run exits 0"
check "$(grep -v '^env ' "$FAKE_LOG")" $'apt-get update\n'"$download --no-install-recommends cmake ninja-build"$'\n'"$install --no-install-recommends cmake ninja-build" \
  "update, download, install, options and packages passed through"

start=$SECONDS
PLAN_update="hang ok" run cmake
elapsed=$((SECONDS - start))
check "$status" 0 "a hung update is killed and the retry succeeds"
check "$(grep -v '^env ' "$FAKE_LOG")" $'apt-get update\napt-get update\n'"$download cmake"$'\n'"$install cmake" \
  "the hang costs one attempt and the install follows the retry"
check "$((elapsed < 20))" 1 "the hang was bounded by the time limit (took ${elapsed}s, the fake sleeps 60)"
check "$(grep -c 'timed out after 1s (attempt 1 of 3)' "$work/out")" 1 "the timeout is reported as a warning"

PLAN_download="hang ok" run cmake
check "$status" 0 "a hung download is killed and the retry succeeds"
check "$(grep -v '^env ' "$FAKE_LOG" | tr '\n' ' ')" \
  "apt-get update $download cmake apt-get update $download cmake $install cmake " \
  "between download attempts the index is refreshed and dpkg is left alone"

PLAN_download="fail fail fail" run cmake
check "$status" 1 "three failed downloads exit 1"
check "$(grep -c "^$install" "$FAKE_LOG")" 0 "install is not attempted after the download failed"

PLAN_install="fail fail fail" run cmake
check "$status" 1 "three failed installs exit 1"
check "$(grep -c "^$install" "$FAKE_LOG")" 3 "install was tried three times, not more"
check "$(grep -v '^env ' "$FAKE_LOG" | tr '\n' ' ')" \
  "apt-get update $download cmake $install cmake $repair $install cmake $repair $install cmake " \
  "between install attempts dpkg is repaired"
check "$(grep -c '^env DEBIAN_FRONTEND=noninteractive' "$FAKE_LOG")" 9 "every privileged command gets DEBIAN_FRONTEND"
check "$(grep -c '::error::apt-get install failed after 3 attempts' "$work/out")" 1 "the failure is an error annotation"

FAKE_CUT="libfoo:arm64 libbar" PLAN_install="fail ok" run cmake
check "$(grep -- '--fix-broken' "$FAKE_LOG")" "${repair#dpkg --configure -a } libfoo:arm64 libbar" \
  "packages cut off while unpacking are reinstalled by name"

PLAN_update="fail fail fail" run cmake
check "$status" 1 "a failed update exits 1"
check "$(grep -c '^apt-get install' "$FAKE_LOG")" 0 "nothing is downloaded or installed after update failed"

PLAN_install="fail ok" run cmake
check "$status" 0 "one failed install then success exits 0"

PLAN_install="fail ok" PLAN_fix="fail" run cmake
check "$status" 0 "a failed repair does not stop the next attempt"

start=$SECONDS
PLAN_install="hang ok" run cmake
check "$status" 0 "a hung install is killed and the retry succeeds"
check "$((SECONDS - start < 20))" 1 "the hung install was bounded"

CI_APT_FIRST_TIMEOUT=1 CI_APT_TIMEOUT=10 PLAN_download="slow slow" run cmake
check "$status" 0 "a later download attempt gets the longer time limit"
check "$(grep -c "^$download" "$FAKE_LOG")" 2 "only the first download attempt is cut short"

# The list as the runners have it, and which mirror comes first at every call.
azure="http://azure.archive.ubuntu.com/ubuntu/"
archive="https://archive.ubuntu.com/ubuntu/"
security="https://security.ubuntu.com/ubuntu/"
with_mirrors() {
  local mirror n=0
  : > "$CI_APT_MIRRORS"
  for mirror in $1; do printf '%s\tpriority:%d\n' "$mirror" "$((++n))" >> "$CI_APT_MIRRORS"; done
  rm -f "$work/mirrors.log"
  run cmake
  used="$(tr '\n' ' ' < "$work/mirrors.log")"
  left="$(cut -f 1 "$CI_APT_MIRRORS" | tr '\n' ' ')"
  rm -f "$CI_APT_MIRRORS"*
}

with_mirrors "$azure $archive $security"
check "$left" "$azure $archive $security " "a clean run leaves the mirror list alone"

PLAN_download="hang ok" with_mirrors "$azure $archive $security"
check "$status" 0 "a download from a slow mirror succeeds on the retry"
check "$used" "update from $azure install from $azure update from $archive install from $archive install from $archive " \
  "after a slow download the index and the packages come from the next mirror"
check "$left" "$archive $security " "only the mirror of the cloud is taken out"

PLAN_download="hang hang ok" with_mirrors "$azure $archive $security"
check "$left" "$archive $security " "a second slow download takes no other mirror out"

PLAN_update="hang ok" with_mirrors "$azure $archive $security"
check "$used" "update from $azure update from $archive install from $archive install from $archive " \
  "after a slow update the next mirror is asked"

PLAN_install="fail ok" with_mirrors "$azure $archive $security"
check "$left" "$azure $archive $security " "a failed install does not blame the mirror"

PLAN_download="hang ok" with_mirrors "$azure"
check "$left" "$azure " "the only mirror stays in the list"

run
check "$status" 2 "no packages is a usage error"

exit "$failed"
