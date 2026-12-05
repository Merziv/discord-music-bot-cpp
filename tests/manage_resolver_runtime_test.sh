#!/usr/bin/env bash

set -euo pipefail

TEST_SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
readonly TEST_SCRIPT_DIR
REPO_ROOT_REAL="$(cd -- "${TEST_SCRIPT_DIR}/.." && pwd -P)"
readonly REPO_ROOT_REAL
MANAGER_SCRIPT="${REPO_ROOT_REAL}/scripts/manage-resolver-runtime.sh"
readonly MANAGER_SCRIPT

tmp_root="$(mktemp -d)"
cleanup_tmp_root() {
  if [[ -d "${tmp_root}" ]]; then
    chmod -R u+rwX -- "${tmp_root}" 2>/dev/null || true
    rm -rf -- "${tmp_root}"
  fi
}
trap cleanup_tmp_root EXIT

fail() {
  printf 'FAIL: %s\n' "$*" >&2
  exit 1
}

assert_verify_passes() {
  local label="$1"
  if ! RUNTIME_MANAGER_ROOT="${tmp_root}" bash "${MANAGER_SCRIPT}" verify >/dev/null 2>&1; then
    fail "${label}: expected verify to exit 0"
  fi
}

assert_verify_fails() {
  local label="$1"
  if RUNTIME_MANAGER_ROOT="${tmp_root}" bash "${MANAGER_SCRIPT}" verify >/dev/null 2>&1; then
    fail "${label}: expected verify to exit non-zero"
  fi
}

setup_sandbox() {
  local yt_dlp_version='2026.08.19'
  local yt_dlp_asset='yt-dlp'
  local deno_version='2.9.5'
  local deno_asset='deno-x86_64-unknown-linux-gnu.zip'

  local yt_dlp_rel="${tmp_root}/.runtime/releases/yt-dlp/${yt_dlp_version}-${yt_dlp_asset}"
  local deno_rel="${tmp_root}/.runtime/releases/deno/${deno_version}"

  mkdir -p -- \
    "${yt_dlp_rel}" \
    "${deno_rel}" \
    "${tmp_root}/.runtime/generations" \
    "${tmp_root}/.runtime/current" \
    "${tmp_root}/.runtime/cache"

  # Build a real executable Python zipapp with two modules so compileall populates __pycache__.
  python3 - "${yt_dlp_rel}/yt-dlp" "${yt_dlp_version}" <<'PYTHON'
import io
import os
import sys
import zipfile

output_path, version = sys.argv[1], sys.argv[2]
buf = io.BytesIO()
with zipfile.ZipFile(buf, 'w', compression=zipfile.ZIP_DEFLATED) as zf:
    zf.writestr(
        '__main__.py',
        'import sys\n'
        'from helper import get_version\n\n'
        'if "--version" in sys.argv:\n'
        '    print(get_version())\n'
        'else:\n'
        '    print("fake-yt-dlp")\n',
    )
    zf.writestr(
        'helper.py',
        f'def get_version():\n    return {version!r}\n',
    )

with open(output_path, 'wb') as out:
    out.write(b'#!/usr/bin/env python3\n')
    out.write(buf.getvalue())
os.chmod(output_path, 0o755)
PYTHON

  cat > "${deno_rel}/deno" <<EOF
#!/bin/sh
if [ "\${1:-}" = "--version" ]; then
  printf 'deno %s (test)\n' '${deno_version}'
  exit 0
fi
printf 'fake-deno\n'
EOF
  chmod 0755 -- "${deno_rel}/deno"

  local deno_archive_sha='0000000000000000000000000000000000000000000000000000000000000000'
  printf '%s\n' "${deno_archive_sha}" > "${deno_rel}/.source-archive.sha256"

  local yt_dlp_sha deno_bin_sha
  yt_dlp_sha="$(sha256sum -- "${yt_dlp_rel}/yt-dlp")"
  yt_dlp_sha="${yt_dlp_sha%% *}"
  deno_bin_sha="$(sha256sum -- "${deno_rel}/deno")"
  deno_bin_sha="${deno_bin_sha%% *}"

  cat > "${tmp_root}/resolver-runtime.lock" <<EOF
YT_DLP_VERSION='${yt_dlp_version}'
YT_DLP_ASSET='${yt_dlp_asset}'
YT_DLP_URL='https://github.com/yt-dlp/yt-dlp/releases/download/${yt_dlp_version}/${yt_dlp_asset}'
YT_DLP_SHA256='${yt_dlp_sha}'

DENO_VERSION='${deno_version}'
DENO_ASSET='${deno_asset}'
DENO_URL='https://github.com/denoland/deno/releases/download/v${deno_version}/${deno_asset}'
DENO_SHA256='${deno_archive_sha}'
DENO_BINARY_SHA256='${deno_bin_sha}'
EOF

  (
    export RUNTIME_MANAGER_ROOT="${tmp_root}"
    # shellcheck source=../scripts/manage-resolver-runtime.sh
    source "${MANAGER_SCRIPT}"
    [[ "${RUNTIME_ROOT}" == "${tmp_root}/.runtime" ]] \
      || fail "RUNTIME_MANAGER_ROOT was not honored when sourcing manager script"
    load_lock_file
    work_dir="$(mktemp -d "${RUNTIME_ROOT}/.install.XXXXXXXX")"
    install_yt_dlp_fastpath "$(yt_dlp_release_dir)"
    install_pair_generation
    migrate_current_wrappers
    ensure_fastpath_wrapper
    activate_pair_generation
  )
}

setup_sandbox

yt_dlp_rel="${tmp_root}/.runtime/releases/yt-dlp/2026.08.19-yt-dlp"

# Test 1: verify passes on valid layout with __pycache__ and read-only release dir.
[[ -d "${yt_dlp_rel}/src/__pycache__" ]] || fail "Test 1 setup: missing __pycache__ directory"
find "${yt_dlp_rel}/src/__pycache__" -type f -name '*.pyc' | grep -q . \
  || fail "Test 1 setup: missing precompiled .pyc files in __pycache__"
chmod -R a-w -- "${yt_dlp_rel}"
assert_verify_passes "Test 1 (valid layout with __pycache__ and read-only release dir)"
chmod -R u+w -- "${yt_dlp_rel}"
printf 'PASS: Test 1\n'

# Test 2: verify fails on tampered yt-dlp-fast launcher (with identical --version output).
cp -- "${yt_dlp_rel}/yt-dlp-fast" "${tmp_root}/yt-dlp-fast.bak"
printf '\n# tampered\n' >> "${yt_dlp_rel}/yt-dlp-fast"
assert_verify_fails "Test 2 (tampered yt-dlp-fast launcher)"
mv -f -- "${tmp_root}/yt-dlp-fast.bak" "${yt_dlp_rel}/yt-dlp-fast"
chmod 0755 -- "${yt_dlp_rel}/yt-dlp-fast"
assert_verify_passes "Test 2 restore"
printf 'PASS: Test 2\n'

# Test 3: verify fails on tampered or extra src/*.py file.
cp -- "${yt_dlp_rel}/src/helper.py" "${tmp_root}/helper.py.bak"
printf '\n# tampered\n' >> "${yt_dlp_rel}/src/helper.py"
assert_verify_fails "Test 3a (tampered src/helper.py)"
mv -f -- "${tmp_root}/helper.py.bak" "${yt_dlp_rel}/src/helper.py"
assert_verify_passes "Test 3a restore"

printf 'injected = True\n' > "${yt_dlp_rel}/src/injected.py"
assert_verify_fails "Test 3b (extra src/injected.py)"
rm -f -- "${yt_dlp_rel}/src/injected.py"
assert_verify_passes "Test 3b restore"
printf 'PASS: Test 3\n'

# Test 4: verify waits for active .install.lock instead of failing immediately.
: > "${tmp_root}/.runtime/.install.lock"
(
  exec 8>"${tmp_root}/.runtime/.install.lock"
  flock -x 8
  mv -- "${tmp_root}/.runtime/active-generation" "${tmp_root}/.runtime/active-generation.held"
  sleep 0.3
  mv -- "${tmp_root}/.runtime/active-generation.held" "${tmp_root}/.runtime/active-generation"
) &
lock_holder_pid=$!

wait_attempts=0
while [[ ! -L "${tmp_root}/.runtime/active-generation.held" ]]; do
  wait_attempts=$((wait_attempts + 1))
  [[ ${wait_attempts} -le 100 ]] || fail "Test 4 setup: lock holder did not stage active-generation"
  sleep 0.02
done

assert_verify_passes "Test 4 (verify waits for .install.lock)"
wait "${lock_holder_pid}" || fail "Test 4: lock holder subshell failed"
printf 'PASS: Test 4\n'

# Test 5: verify passes with shared flock on read-only .runtime and read-only .install.lock.
chmod 0444 -- "${tmp_root}/.runtime/.install.lock"
chmod 0555 -- "${tmp_root}/.runtime"
assert_verify_passes "Test 5 (read-only .runtime and .install.lock)"
chmod 0755 -- "${tmp_root}/.runtime"
chmod 0644 -- "${tmp_root}/.runtime/.install.lock"
printf 'PASS: Test 5\n'

# Test 6: install_generation upgrades an active legacy 2-link generation safely.
gen_dir="${tmp_root}/.runtime/generations/yt-dlp-2026.08.19-yt-dlp--deno-2.9.5"
rm -f -- "${gen_dir}/yt-dlp-fast"
(
  export RUNTIME_MANAGER_ROOT="${tmp_root}"
  # shellcheck source=../scripts/manage-resolver-runtime.sh
  source "${MANAGER_SCRIPT}"
  load_lock_file
  work_dir="$(mktemp -d "${RUNTIME_ROOT}/.install.XXXXXXXX")"
  install_pair_generation
)
assert_verify_passes "Test 6 (legacy 2-link generation upgrade)"
leftover_migrating="$(find "${tmp_root}/.runtime/generations" -maxdepth 1 -name '*.migrating.*')"
[[ -z "${leftover_migrating}" ]] || fail "Test 6: leftover migrating generation directory found: ${leftover_migrating}"
printf 'PASS: Test 6\n'

# Test 7: upgrading an existing pre-manifest fastpath (missing .fastpath.sha256 + stale src) succeeds cleanly.
rm -f -- "${yt_dlp_rel}/.fastpath.sha256"
printf 'stale = True\n' > "${yt_dlp_rel}/src/stale_untracked.py"
assert_verify_fails "Test 7 setup (missing .fastpath.sha256)"
(
  export RUNTIME_MANAGER_ROOT="${tmp_root}"
  # shellcheck source=../scripts/manage-resolver-runtime.sh
  source "${MANAGER_SCRIPT}"
  load_lock_file
  work_dir="$(mktemp -d "${RUNTIME_ROOT}/.install.XXXXXXXX")"
  install_yt_dlp_fastpath "$(yt_dlp_release_dir)"
)
assert_verify_passes "Test 7 (upgrade pre-manifest fastpath)"
[[ ! -e "${yt_dlp_rel}/src/stale_untracked.py" ]] \
  || fail "Test 7: stale untracked file survived fastpath upgrade"
leftover_fastpath_staging="$(find "${yt_dlp_rel}" -maxdepth 1 -name '.fastpath-staging.*')"
[[ -z "${leftover_fastpath_staging}" ]] \
  || fail "Test 7: leftover fastpath staging directory found: ${leftover_fastpath_staging}"
printf 'PASS: Test 7\n'

# Test 8: verify ignores Trojan stdlib modules in release_dir or PYTHONPATH (python3 -I).
printf 'import sys\nsys.exit(0)\n' > "${yt_dlp_rel}/re.py"
printf 'injected = True\n' > "${yt_dlp_rel}/src/injected.py"
assert_verify_fails "Test 8a (Trojan re.py in release_dir with untracked src/injected.py)"
if PYTHONPATH="${yt_dlp_rel}" RUNTIME_MANAGER_ROOT="${tmp_root}/" bash "${MANAGER_SCRIPT}" verify >/dev/null 2>&1; then
  fail "Test 8b (Trojan PYTHONPATH and trailing-slash RUNTIME_MANAGER_ROOT): expected verify to exit non-zero"
fi
rm -f -- "${yt_dlp_rel}/src/injected.py"
cp -- "${yt_dlp_rel}/yt-dlp-fast" "${tmp_root}/yt-dlp-fast.bak"
printf '\n# tampered\n' >> "${yt_dlp_rel}/yt-dlp-fast"
assert_verify_fails "Test 8c (Trojan re.py in release_dir with tampered yt-dlp-fast)"
mv -f -- "${tmp_root}/yt-dlp-fast.bak" "${yt_dlp_rel}/yt-dlp-fast"
chmod 0755 -- "${yt_dlp_rel}/yt-dlp-fast"
rm -f -- "${yt_dlp_rel}/re.py"
assert_verify_passes "Test 8 restore"
if ! RUNTIME_MANAGER_ROOT="${tmp_root}/" bash "${MANAGER_SCRIPT}" verify >/dev/null 2>&1; then
  fail "Test 8d (trailing-slash RUNTIME_MANAGER_ROOT): expected verify to exit 0"
fi
printf 'PASS: Test 8\n'

# Test 9: verify fails when a subdirectory under src/ is unreadable (fail-closed os.walk).
if [[ "$(id -u)" -ne 0 ]]; then
  mkdir -p -- "${yt_dlp_rel}/src/hidden"
  chmod 000 -- "${yt_dlp_rel}/src/hidden"
  assert_verify_fails "Test 9 (unreadable src/hidden subdirectory)"
  chmod 755 -- "${yt_dlp_rel}/src/hidden"
  rmdir -- "${yt_dlp_rel}/src/hidden"
  assert_verify_passes "Test 9 restore"
  printf 'PASS: Test 9\n'
else
  printf 'SKIP: Test 9 (running as root; chmod 000 remains readable)\n'
fi
