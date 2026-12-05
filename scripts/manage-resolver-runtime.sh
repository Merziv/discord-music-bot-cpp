#!/usr/bin/env bash

set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
readonly SCRIPT_DIR
REPO_ROOT="${RUNTIME_MANAGER_ROOT:-$(cd -- "${SCRIPT_DIR}/.." && pwd -P)}"
while [[ "${REPO_ROOT}" != '/' && "${REPO_ROOT}" == */ ]]; do
  REPO_ROOT="${REPO_ROOT%/}"
done
readonly REPO_ROOT
readonly LOCK_FILE="${REPO_ROOT}/resolver-runtime.lock"
readonly RUNTIME_ROOT="${REPO_ROOT}/.runtime"
readonly RELEASES_ROOT="${RUNTIME_ROOT}/releases"
readonly GENERATIONS_ROOT="${RUNTIME_ROOT}/generations"
readonly CURRENT_ROOT="${RUNTIME_ROOT}/current"
readonly ACTIVE_GENERATION_LINK="${RUNTIME_ROOT}/active-generation"
readonly CACHE_ROOT="${RUNTIME_ROOT}/cache"
readonly RUNTIME_VERSION_TIMEOUT='60s'
readonly CHILD_PATH='/usr/bin:/bin'

work_dir=''
cache_probe=''
temporary_link=''
fastpath_staging_dir=''
install_lock_held=false

die() {
  printf 'error: %s\n' "$*" >&2
  exit 1
}

usage() {
  cat <<'EOF'
Usage: scripts/manage-resolver-runtime.sh <install|verify>

  install  Download the pinned releases, verify upstream checksums, and atomically
           activate them under .runtime/current.
  verify   Offline-only validation of the installed files, versions, checksums,
           and active symlinks. This command never downloads or updates anything.
EOF
}

require_command() {
  command -v "$1" >/dev/null 2>&1 || die "required command is not installed: $1"
}

cleanup() {
  if [[ -n "${temporary_link}" && -L "${temporary_link}" ]]; then
    case "${temporary_link}" in
      "${RUNTIME_ROOT}/.active-generation.new.$$"|"${CURRENT_ROOT}"/.*.new."$$")
        rm -f -- "${temporary_link}"
        ;;
      *)
        printf 'warning: refusing to remove unexpected temporary link: %s\n' \
          "${temporary_link}" >&2
        ;;
    esac
  fi
  if [[ -n "${cache_probe}" && -f "${cache_probe}" && ! -L "${cache_probe}" ]]; then
    case "${cache_probe}" in
      "${CACHE_ROOT}"/.write-probe.*)
        rm -f -- "${cache_probe}"
        ;;
      *)
        printf 'warning: refusing to remove unexpected cache probe: %s\n' "${cache_probe}" >&2
        ;;
    esac
  fi
  if [[ -n "${fastpath_staging_dir}" && -d "${fastpath_staging_dir}" ]]; then
    case "${fastpath_staging_dir}" in
      "${RELEASES_ROOT}"/yt-dlp/*/.fastpath-staging.*)
        rm -rf -- "${fastpath_staging_dir}"
        ;;
      *)
        printf 'warning: refusing to remove unexpected fastpath staging path: %s\n' \
          "${fastpath_staging_dir}" >&2
        ;;
    esac
  fi
  if [[ -n "${work_dir}" && -d "${work_dir}" ]]; then
    case "${work_dir}" in
      "${RUNTIME_ROOT}"/.install.*)
        rm -rf -- "${work_dir}"
        ;;
      *)
        printf 'warning: refusing to remove unexpected temporary path: %s\n' "${work_dir}" >&2
        ;;
    esac
  fi
}

trap cleanup EXIT

load_lock_file() {
  [[ -f "${LOCK_FILE}" ]] || die "runtime lock file not found: ${LOCK_FILE}"

  # shellcheck source=../resolver-runtime.lock
  source "${LOCK_FILE}"

  local name
  for name in \
    YT_DLP_VERSION YT_DLP_ASSET YT_DLP_URL YT_DLP_SHA256 \
    DENO_VERSION DENO_ASSET DENO_URL DENO_SHA256 DENO_BINARY_SHA256; do
    [[ -n "${!name:-}" ]] || die "missing ${name} in ${LOCK_FILE}"
  done

  local component value
  for component in YT_DLP_VERSION YT_DLP_ASSET DENO_VERSION DENO_ASSET; do
    value="${!component}"
    [[ "${value}" =~ ^[A-Za-z0-9][A-Za-z0-9._-]*$ && ${#value} -le 128 ]] \
      || die "${component} is not a safe runtime path component"
  done
  value="${YT_DLP_VERSION}-${YT_DLP_ASSET}"
  [[ ${#value} -le 240 ]] || die 'combined yt-dlp release name is too long'
  value="yt-dlp-${YT_DLP_VERSION}-${YT_DLP_ASSET}--deno-${DENO_VERSION}"
  [[ ${#value} -le 240 ]] || die 'combined resolver generation name is too long'

  [[ "${YT_DLP_URL}" == https://github.com/yt-dlp/yt-dlp/releases/download/* ]] \
    || die 'YT_DLP_URL must reference the official yt-dlp GitHub releases'
  [[ "${YT_DLP_URL##*/}" == "${YT_DLP_ASSET}" ]] \
    || die 'YT_DLP_URL basename must match YT_DLP_ASSET'
  [[ "${DENO_URL}" == https://github.com/denoland/deno/releases/download/* ]] \
    || die 'DENO_URL must reference the official Deno GitHub releases'
  [[ "${DENO_URL##*/}" == "${DENO_ASSET}" ]] \
    || die 'DENO_URL basename must match DENO_ASSET'
  [[ "${YT_DLP_SHA256}" =~ ^[0-9a-f]{64}$ ]] || die 'YT_DLP_SHA256 is invalid'
  [[ "${DENO_SHA256}" =~ ^[0-9a-f]{64}$ ]] || die 'DENO_SHA256 is invalid'
  [[ "${DENO_BINARY_SHA256}" =~ ^[0-9a-f]{64}$ ]] \
    || die 'DENO_BINARY_SHA256 is invalid'
}

yt_dlp_release_dir() {
  # Include the distribution asset so switching packaging for the same
  # upstream version creates a new immutable release instead of overwriting it.
  printf '%s/yt-dlp/%s-%s' "${RELEASES_ROOT}" "${YT_DLP_VERSION}" "${YT_DLP_ASSET}"
}

deno_release_dir() {
  printf '%s/deno/%s' "${RELEASES_ROOT}" "${DENO_VERSION}"
}

pair_generation_name() {
  printf 'yt-dlp-%s-%s--deno-%s' "${YT_DLP_VERSION}" "${YT_DLP_ASSET}" "${DENO_VERSION}"
}

pair_generation_dir() {
  printf '%s/%s' "${GENERATIONS_ROOT}" "$(pair_generation_name)"
}

# Prints the version reported by a yt-dlp entry point, using the same isolated
# environment the bot spawns resolver processes with.
run_resolver_version() {
  local executable="$1"
  env -i \
    PATH="${CHILD_PATH}" \
    LANG='C.UTF-8' \
    LC_ALL='C.UTF-8' \
    PYTHONNOUSERSITE='1' \
    PYTHONSAFEPATH='1' \
    PYTHONDONTWRITEBYTECODE='1' \
    timeout --signal=TERM --kill-after=5s "${RUNTIME_VERSION_TIMEOUT}" \
    "${executable}" --ignore-config --no-plugin-dirs --version
}

run_yt_dlp_version() {
  local executable="$1"
  local version_output
  version_output="$(run_resolver_version "${executable}")" || return 1
  [[ "${version_output}" == "${YT_DLP_VERSION}" ]]
}

run_deno_version() {
  local executable="$1"
  local version_output
  if ! version_output="$(
    env -i \
      PATH="${CHILD_PATH}" \
      LANG='C.UTF-8' \
      LC_ALL='C.UTF-8' \
      PYTHONNOUSERSITE='1' \
      PYTHONSAFEPATH='1' \
      PYTHONDONTWRITEBYTECODE='1' \
      timeout --signal=TERM --kill-after=5s "${RUNTIME_VERSION_TIMEOUT}" \
      "${executable}" --version
  )"; then
    return 1
  fi
  local version_line="${version_output%%$'\n'*}"
  [[ "${version_line}" == "deno ${DENO_VERSION} "* ]]
}

verify_yt_dlp_release() {
  local release_dir
  release_dir="$(yt_dlp_release_dir)"
  local executable="${release_dir}/yt-dlp"

  [[ -d "${release_dir}" && ! -L "${release_dir}" ]] || return 1
  [[ -f "${executable}" && -x "${executable}" && ! -L "${executable}" ]] || return 1
  printf '%s  %s\n' "${YT_DLP_SHA256}" "${executable}" | sha256sum --check --status - \
    || return 1
  run_yt_dlp_version "${executable}"
}

# The zipapp cannot cache compiled bytecode, so `zipimport` recompiles every
# yt-dlp module on each run and costs roughly a second per resolver invocation.
# The fast path is the same checksum-verified release unpacked into a plain
# directory with a pre-built __pycache__, which the launcher executes instead.
# Writes sorted SHA-256 entries for yt-dlp-fast and every src/**/*.py file
# relative to the given directory into <dir>/.fastpath.sha256.
write_fastpath_manifest() {
  local release_dir="$1"
  local manifest_tmp="${release_dir}/.fastpath.sha256.tmp.$$"

  [[ -d "${release_dir}/src" && ! -L "${release_dir}/src" ]] \
    || die "cannot write fast path manifest without source directory: ${release_dir}"
  [[ -f "${release_dir}/yt-dlp-fast" && ! -L "${release_dir}/yt-dlp-fast" ]] \
    || die "cannot write fast path manifest without launcher: ${release_dir}"

  if ! (
    cd -- "${release_dir}"
    {
      printf '%s\0' 'yt-dlp-fast'
      find src -type f -name '*.py' -print0
    } | LC_ALL=C sort -z | xargs -0 sha256sum --
  ) > "${manifest_tmp}"; then
    rm -f -- "${manifest_tmp}"
    return 1
  fi
  mv -Tf -- "${manifest_tmp}" "${release_dir}/.fastpath.sha256"
}

verify_yt_dlp_fastpath() {
  local release_dir="$1"
  local zipapp="${release_dir}/yt-dlp"
  local source_dir="${release_dir}/src"
  local launcher="${release_dir}/yt-dlp-fast"
  local manifest="${release_dir}/.fastpath.sha256"

  [[ -d "${source_dir}" && ! -L "${source_dir}" ]] || return 1
  [[ -f "${source_dir}/__main__.py" && ! -L "${source_dir}/__main__.py" ]] || return 1
  [[ -f "${launcher}" && -x "${launcher}" && ! -L "${launcher}" ]] || return 1
  [[ -f "${zipapp}" && -x "${zipapp}" && ! -L "${zipapp}" ]] || return 1
  [[ -f "${manifest}" && ! -L "${manifest}" ]] || return 1

  (
    cd -- "${release_dir}"
    sha256sum --check --strict --status .fastpath.sha256 || exit 1
    PATH="${CHILD_PATH}" python3 -I - <<'PYTHON'
import os
import re
import sys

line_re = re.compile(r'^[0-9a-f]{64}  (.+)\n$')
manifest_paths = []
with open('.fastpath.sha256', encoding='utf-8') as manifest_file:
    for line in manifest_file:
        match = line_re.match(line)
        if not match:
            sys.exit(1)
        manifest_paths.append(match.group(1))

def fail_walk(_err):
    sys.exit(1)

actual_paths = ['yt-dlp-fast']
for root, dirs, files in os.walk('src', onerror=fail_walk, followlinks=False):
    for name in dirs + files:
        if os.path.islink(os.path.join(root, name)):
            sys.exit(1)
    dirs.sort()
    for name in files:
        if name.endswith('.py'):
            actual_paths.append(os.path.join(root, name))
actual_paths.sort()

if len(manifest_paths) != len(set(manifest_paths)) or sorted(manifest_paths) != actual_paths:
    sys.exit(1)
PYTHON
  ) || return 1

  local fastpath_version zipapp_version
  fastpath_version="$(run_resolver_version "${launcher}")" || return 1
  zipapp_version="$(run_resolver_version "${zipapp}")" || return 1
  [[ -n "${fastpath_version}" && "${fastpath_version}" == "${zipapp_version}" ]]
}

verify_deno_release() {
  local release_dir
  release_dir="$(deno_release_dir)"
  local executable="${release_dir}/deno"
  local source_checksum_file="${release_dir}/.source-archive.sha256"

  [[ -d "${release_dir}" && ! -L "${release_dir}" ]] || return 1
  [[ -f "${executable}" && -x "${executable}" && ! -L "${executable}" ]] || return 1
  [[ -f "${source_checksum_file}" && ! -L "${source_checksum_file}" ]] || return 1
  [[ "$(<"${source_checksum_file}")" == "${DENO_SHA256}" ]] || return 1
  printf '%s  %s\n' "${DENO_BINARY_SHA256}" "${executable}" \
    | sha256sum --check --status - || return 1
  run_deno_version "${executable}"
}

link_has_target() {
  local link_path="$1"
  local expected_target="$2"
  [[ -L "${link_path}" ]] && [[ "$(readlink -- "${link_path}")" == "${expected_target}" ]]
}

verify_generation() (
  local generation_dir="$1"
  local expected_yt_dlp_target="$2"
  local expected_deno_target="$3"
  local expected_fastpath_target="$4"

  [[ -d "${generation_dir}" && ! -L "${generation_dir}" ]] || return 1
  shopt -s dotglob nullglob
  local entries=("${generation_dir}"/*)
  [[ ${#entries[@]} -eq 3 ]] || return 1
  link_has_target "${generation_dir}/yt-dlp" "${expected_yt_dlp_target}" || return 1
  link_has_target "${generation_dir}/yt-dlp-fast" "${expected_fastpath_target}" || return 1
  link_has_target "${generation_dir}/deno" "${expected_deno_target}"
)

# Recognises a generation created before the fast path existed. Such a directory
# holds nothing but the two expected symlinks, so it can be rebuilt losslessly.
generation_is_legacy_pair() (
  local generation_dir="$1"
  local expected_yt_dlp_target="$2"
  local expected_deno_target="$3"

  [[ -d "${generation_dir}" && ! -L "${generation_dir}" ]] || return 1
  shopt -s dotglob nullglob
  local entries=("${generation_dir}"/*)
  [[ ${#entries[@]} -eq 2 ]] || return 1
  link_has_target "${generation_dir}/yt-dlp" "${expected_yt_dlp_target}" || return 1
  link_has_target "${generation_dir}/deno" "${expected_deno_target}"
)

verify_pair_generation() {
  verify_generation \
    "$(pair_generation_dir)" \
    "../../releases/yt-dlp/${YT_DLP_VERSION}-${YT_DLP_ASSET}/yt-dlp" \
    "../../releases/deno/${DENO_VERSION}/deno" \
    "../../releases/yt-dlp/${YT_DLP_VERSION}-${YT_DLP_ASSET}/yt-dlp-fast"
}

verify_cache_directory() {
  [[ -d "${CACHE_ROOT}" && -w "${CACHE_ROOT}" && ! -L "${CACHE_ROOT}" ]] || return 1
  if ! cache_probe="$(mktemp "${CACHE_ROOT}/.write-probe.XXXXXXXX")"; then
    return 1
  fi
  if ! printf 'resolver cache write probe\n' >"${cache_probe}"; then
    rm -f -- "${cache_probe}" || true
    cache_probe=''
    return 1
  fi
  if ! rm -f -- "${cache_probe}"; then
    return 1
  fi
  cache_probe=''
}

verify_all() {
  require_command env
  require_command flock
  require_command mktemp
  require_command rm
  require_command sha256sum
  require_command readlink
  require_command timeout
  PATH="${CHILD_PATH}" require_command python3

  [[ -d "${RUNTIME_ROOT}" && ! -L "${RUNTIME_ROOT}" ]] \
    || die "runtime root is missing, not a directory, or a symlink: ${RUNTIME_ROOT}"

  local lock_fd_opened=false
  if ! ${install_lock_held}; then
    local lock_file="${RUNTIME_ROOT}/.install.lock"
    if [[ -L "${lock_file}" ]]; then
      die "install lock path must not be a symlink: ${lock_file}"
    elif [[ -f "${lock_file}" ]]; then
      exec 9<"${lock_file}"
      flock -s 9
      lock_fd_opened=true
    elif [[ -e "${lock_file}" ]]; then
      die "install lock path is not a regular file: ${lock_file}"
    elif [[ -w "${RUNTIME_ROOT}" ]]; then
      exec 9>"${lock_file}"
      flock -s 9
      lock_fd_opened=true
    fi
  fi

  [[ -d "${RELEASES_ROOT}" && ! -L "${RELEASES_ROOT}" ]] \
    || die "release root is missing, not a directory, or a symlink: ${RELEASES_ROOT}"
  [[ -d "${GENERATIONS_ROOT}" && ! -L "${GENERATIONS_ROOT}" ]] \
    || die "generation root is missing, not a directory, or a symlink: ${GENERATIONS_ROOT}"
  [[ -d "${CURRENT_ROOT}" && ! -L "${CURRENT_ROOT}" ]] \
    || die "current runtime root is missing, not a directory, or a symlink: ${CURRENT_ROOT}"
  verify_yt_dlp_release || die "yt-dlp ${YT_DLP_VERSION} failed verification"
  verify_yt_dlp_fastpath "$(yt_dlp_release_dir)" \
    || die "the yt-dlp ${YT_DLP_VERSION} fast path failed verification"
  verify_deno_release || die "Deno ${DENO_VERSION} failed verification"
  verify_pair_generation || die "resolver pair generation failed verification"
  link_has_target "${ACTIVE_GENERATION_LINK}" "generations/$(pair_generation_name)" \
    || die "active resolver generation has an unexpected target: ${ACTIVE_GENERATION_LINK}"
  link_has_target "${CURRENT_ROOT}/yt-dlp" '../active-generation/yt-dlp' \
    || die "stable yt-dlp runtime link is missing or invalid: ${CURRENT_ROOT}/yt-dlp"
  link_has_target "${CURRENT_ROOT}/yt-dlp-fast" '../active-generation/yt-dlp-fast' \
    || die "stable yt-dlp fast path link is missing or invalid: ${CURRENT_ROOT}/yt-dlp-fast"
  link_has_target "${CURRENT_ROOT}/deno" '../active-generation/deno' \
    || die "stable Deno runtime link is missing or invalid: ${CURRENT_ROOT}/deno"
  verify_cache_directory \
    || die "resolver cache directory cannot create, write, and remove files: ${CACHE_ROOT}"

  if ${lock_fd_opened}; then
    exec 9<&-
  fi

  printf 'resolver runtime verified: yt-dlp %s, Deno %s\n' \
    "${YT_DLP_VERSION}" "${DENO_VERSION}"
}

download() {
  local url="$1"
  local output="$2"

  curl \
    --connect-timeout 15 \
    --fail \
    --location \
    --max-time 300 \
    --max-filesize 268435456 \
    --proto '=https' \
    --proto-redir '=https' \
    --retry 3 \
    --retry-connrefused \
    --retry-max-time 300 \
    --show-error \
    --silent \
    --speed-limit 1024 \
    --speed-time 30 \
    --tlsv1.2 \
    --output "${output}" \
    "${url}"
}

install_yt_dlp() {
  local release_dir
  release_dir="$(yt_dlp_release_dir)"
  if verify_yt_dlp_release; then
    printf 'yt-dlp %s is already installed and verified\n' "${YT_DLP_VERSION}"
    return
  fi
  [[ ! -e "${release_dir}" && ! -L "${release_dir}" ]] \
    || die "existing yt-dlp release is invalid; refusing to overwrite: ${release_dir}"

  local download_path="${work_dir}/${YT_DLP_ASSET}"
  local staging_dir="${work_dir}/yt-dlp-${YT_DLP_VERSION}"
  download "${YT_DLP_URL}" "${download_path}"
  printf '%s  %s\n' "${YT_DLP_SHA256}" "${download_path}" | sha256sum --check --status - \
    || die "yt-dlp checksum verification failed"

  mkdir -p -- "${staging_dir}" "$(dirname -- "${release_dir}")"
  install -m 0755 -- "${download_path}" "${staging_dir}/yt-dlp"
  run_yt_dlp_version "${staging_dir}/yt-dlp" \
    || die "downloaded yt-dlp failed or does not match ${YT_DLP_VERSION}"
  build_fastpath_in_dir "${staging_dir}/yt-dlp" "${staging_dir}"
  verify_yt_dlp_fastpath "${staging_dir}" \
    || die "staged yt-dlp fast path failed verification: ${release_dir}"
  mv -- "${staging_dir}" "${release_dir}"
}

# Unpacks an already checksum-verified yt-dlp zipapp beside itself and compiles
# the bytecode ahead of time. Nothing is downloaded here, so the fast path
# inherits the integrity guarantees of the release it is derived from.
build_fastpath_in_dir() {
  local zipapp_path="$1"
  local target_dir="$2"

  PATH="${CHILD_PATH}" python3 -I - "${zipapp_path}" "${target_dir}/src" <<'PYTHON' \
    || die "failed to unpack the yt-dlp zipapp: ${zipapp_path}"
import sys
import zipfile

archive_path, destination = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(archive_path) as archive:
    for name in archive.namelist():
        parts = name.split('/')
        if name.startswith('/') or '..' in parts or any(part == '' for part in parts[:-1]):
            raise SystemExit(f'refusing to extract unsafe archive member: {name}')
    archive.extractall(destination)
PYTHON

  [[ -f "${target_dir}/src/__main__.py" ]] \
    || die 'the yt-dlp zipapp does not contain an entry point'
  PATH="${CHILD_PATH}" python3 -I -m compileall -q -- "${target_dir}/src" >/dev/null \
    || die 'failed to pre-compile the yt-dlp fast path'

  printf '%s\n' \
    '#!/bin/sh' \
    '# Generated by scripts/manage-resolver-runtime.sh; do not edit.' \
    '# Runs the checksum-verified yt-dlp release from a pre-compiled source tree,' \
    '# so every invocation reuses cached bytecode instead of recompiling the zipapp.' \
    'set -eu' \
    'self=$(readlink -f -- "$0")' \
    'source_dir="${self%/*}/src"' \
    'PYTHONPATH="${source_dir}"' \
    'export PYTHONPATH' \
    'exec python3 "${source_dir}/__main__.py" "$@"' \
    > "${target_dir}/yt-dlp-fast"
  chmod 0755 -- "${target_dir}/yt-dlp-fast"

  write_fastpath_manifest "${target_dir}" \
    || die "failed to write yt-dlp fast path manifest: ${target_dir}"
}

install_yt_dlp_fastpath() {
  local release_dir="$1"
  case "${release_dir}" in
    "${RELEASES_ROOT}/yt-dlp/"?*) ;;
    *) die "refusing to build a resolver fast path outside the yt-dlp releases: ${release_dir}" ;;
  esac
  if verify_yt_dlp_fastpath "${release_dir}"; then
    return
  fi
  [[ -f "${release_dir}/yt-dlp" && -x "${release_dir}/yt-dlp" && ! -L "${release_dir}/yt-dlp" ]] \
    || die "cannot build the resolver fast path: missing yt-dlp zipapp in ${release_dir}"
  [[ -n "${work_dir}" && -d "${work_dir}" ]] \
    || die 'cannot build the resolver fast path without an installation work directory'

  local staging_dir="${release_dir}/.fastpath-staging.$$"
  rm -rf -- "${staging_dir}"
  fastpath_staging_dir="${staging_dir}"
  mkdir -p -- "${staging_dir}"

  build_fastpath_in_dir "${release_dir}/yt-dlp" "${staging_dir}"

  (cd -- "${staging_dir}" && sha256sum --check --strict --status .fastpath.sha256) \
    || die "staged yt-dlp fast path failed checksum verification: ${release_dir}"
  local fastpath_version zipapp_version
  fastpath_version="$(run_resolver_version "${staging_dir}/yt-dlp-fast")" \
    || die "staged yt-dlp fast path failed version check: ${release_dir}"
  zipapp_version="$(run_resolver_version "${release_dir}/yt-dlp")" \
    || die "yt-dlp zipapp failed version check: ${release_dir}"
  [[ -n "${fastpath_version}" && "${fastpath_version}" == "${zipapp_version}" ]] \
    || die "staged yt-dlp fast path version mismatch: ${release_dir}"

  local old_src="${staging_dir}/old-src"
  if [[ -e "${release_dir}/src" || -L "${release_dir}/src" ]]; then
    mv -T -- "${release_dir}/src" "${old_src}"
    if [[ -d "${old_src}" && ! -L "${old_src}" ]]; then
      chmod -R u+rwX -- "${old_src}" 2>/dev/null || true
    fi
  fi
  mv -T -- "${staging_dir}/src" "${release_dir}/src"
  mv -Tf -- "${staging_dir}/yt-dlp-fast" "${release_dir}/yt-dlp-fast"
  mv -Tf -- "${staging_dir}/.fastpath.sha256" "${release_dir}/.fastpath.sha256"
  rm -rf -- "${staging_dir}"
  fastpath_staging_dir=''

  verify_yt_dlp_fastpath "${release_dir}" \
    || die "the generated yt-dlp fast path failed verification: ${release_dir}"
  printf 'built the yt-dlp fast path for %s\n' "${release_dir##*/}"
}

install_deno() {
  local release_dir
  release_dir="$(deno_release_dir)"
  if verify_deno_release; then
    printf 'Deno %s is already installed and verified\n' "${DENO_VERSION}"
    return
  fi
  [[ ! -e "${release_dir}" && ! -L "${release_dir}" ]] \
    || die "existing Deno release is invalid; refusing to overwrite: ${release_dir}"

  local download_path="${work_dir}/${DENO_ASSET}"
  local unpack_dir="${work_dir}/deno-unpacked"
  local staging_dir="${work_dir}/deno-${DENO_VERSION}"
  download "${DENO_URL}" "${download_path}"
  printf '%s  %s\n' "${DENO_SHA256}" "${download_path}" | sha256sum --check --status - \
    || die "Deno archive checksum verification failed"

  mkdir -p -- "${unpack_dir}" "${staging_dir}" "$(dirname -- "${release_dir}")"
  unzip -q -- "${download_path}" -d "${unpack_dir}"
  [[ -f "${unpack_dir}/deno" ]] || die 'Deno archive does not contain the expected executable'
  install -m 0755 -- "${unpack_dir}/deno" "${staging_dir}/deno"
  printf '%s  %s\n' "${DENO_BINARY_SHA256}" "${staging_dir}/deno" \
    | sha256sum --check --status - || die "extracted Deno binary checksum verification failed"

  run_deno_version "${staging_dir}/deno" \
    || die "downloaded Deno failed or does not match ${DENO_VERSION}"

  printf '%s\n' "${DENO_SHA256}" >"${staging_dir}/.source-archive.sha256"
  mv -- "${staging_dir}" "${release_dir}"
}

atomic_symlink() {
  local target="$1"
  local link_path="$2"
  case "${link_path}" in
    "${ACTIVE_GENERATION_LINK}"|"${CURRENT_ROOT}/yt-dlp"|"${CURRENT_ROOT}/yt-dlp-fast"|"${CURRENT_ROOT}/deno") ;;
    *) die "refusing to replace unexpected runtime link: ${link_path}" ;;
  esac
  [[ ! -e "${link_path}" || -L "${link_path}" ]] \
    || die "runtime link path is occupied by a non-symlink: ${link_path}"

  temporary_link="$(dirname -- "${link_path}")/.${link_path##*/}.new.$$"
  rm -f -- "${temporary_link}"
  ln -s -- "${target}" "${temporary_link}"
  if ! mv -Tf -- "${temporary_link}" "${link_path}"; then
    return 1
  fi
  temporary_link=''
}

populate_generation_dir() {
  local dir="$1"
  local yt_dlp_target="$2"
  local deno_target="$3"
  local fastpath_target="$4"

  rm -rf -- "${dir}"
  mkdir -p -- "${dir}"
  ln -s -- "${yt_dlp_target}" "${dir}/yt-dlp"
  ln -s -- "${deno_target}" "${dir}/deno"
  ln -s -- "${fastpath_target}" "${dir}/yt-dlp-fast"
  verify_generation \
    "${dir}" "${yt_dlp_target}" "${deno_target}" "${fastpath_target}"
}

install_generation() {
  local generation_name="$1"
  local yt_dlp_target="$2"
  local deno_target="$3"
  local fastpath_target="$4"
  local generation_dir="${GENERATIONS_ROOT}/${generation_name}"

  if verify_generation \
    "${generation_dir}" "${yt_dlp_target}" "${deno_target}" "${fastpath_target}"; then
    return
  fi

  local staging_dir="${work_dir}/generation-${generation_name}"
  mkdir -p -- "${GENERATIONS_ROOT}"
  populate_generation_dir \
    "${staging_dir}" "${yt_dlp_target}" "${deno_target}" "${fastpath_target}" \
    || die "staged resolver generation failed verification"

  if generation_is_legacy_pair "${generation_dir}" "${yt_dlp_target}" "${deno_target}"; then
    local bridge_name=".${generation_name}.migrating.$$"
    local bridge_dir="${GENERATIONS_ROOT}/${bridge_name}"
    local switched_to_bridge=false

    if link_has_target "${ACTIVE_GENERATION_LINK}" "generations/${generation_name}"; then
      populate_generation_dir \
        "${bridge_dir}" "${yt_dlp_target}" "${deno_target}" "${fastpath_target}" \
        || die "bridge resolver generation failed verification"
      atomic_symlink "generations/${bridge_name}" "${ACTIVE_GENERATION_LINK}"
      switched_to_bridge=true
    fi

    rm -f -- "${generation_dir}/yt-dlp" "${generation_dir}/deno"
    rmdir -- "${generation_dir}" \
      || die "failed to retire the pre-fast-path resolver generation: ${generation_dir}"
    printf 'rebuilding resolver generation %s with the yt-dlp fast path\n' "${generation_name}"

    mv -- "${staging_dir}" "${generation_dir}"
    if ${switched_to_bridge}; then
      atomic_symlink "generations/${generation_name}" "${ACTIVE_GENERATION_LINK}"
      rm -f -- "${bridge_dir}/yt-dlp" "${bridge_dir}/deno" "${bridge_dir}/yt-dlp-fast"
      rmdir -- "${bridge_dir}" || true
    fi
    return
  fi

  [[ ! -e "${generation_dir}" && ! -L "${generation_dir}" ]] \
    || die "existing resolver generation is invalid; refusing to overwrite: ${generation_dir}"

  mv -- "${staging_dir}" "${generation_dir}"
}

install_pair_generation() {
  install_generation \
    "$(pair_generation_name)" \
    "../../releases/yt-dlp/${YT_DLP_VERSION}-${YT_DLP_ASSET}/yt-dlp" \
    "../../releases/deno/${DENO_VERSION}/deno" \
    "../../releases/yt-dlp/${YT_DLP_VERSION}-${YT_DLP_ASSET}/yt-dlp-fast"
}

resolved_release_target() {
  local link_path="$1"
  local release_kind="$2"
  local executable_name="$3"
  local resolved
  resolved="$(readlink -f -- "${link_path}")" || return 1
  [[ -f "${resolved}" && -x "${resolved}" && ! -L "${resolved}" ]] || return 1
  case "${resolved}" in
    "${RELEASES_ROOT}/${release_kind}/"*"/${executable_name}") ;;
    *) return 1 ;;
  esac
  printf '../../releases/%s' "${resolved#"${RELEASES_ROOT}/"}"
}

migrate_current_wrappers() {
  local yt_dlp_link="${CURRENT_ROOT}/yt-dlp"
  local deno_link="${CURRENT_ROOT}/deno"
  local yt_dlp_present=false
  local deno_present=false
  [[ -e "${yt_dlp_link}" || -L "${yt_dlp_link}" ]] && yt_dlp_present=true
  [[ -e "${deno_link}" || -L "${deno_link}" ]] && deno_present=true

  if ! ${yt_dlp_present} && ! ${deno_present}; then
    atomic_symlink '../active-generation/yt-dlp' "${yt_dlp_link}"
    atomic_symlink '../active-generation/deno' "${deno_link}"
    return
  fi

  if ${yt_dlp_present} && ! ${deno_present}; then
    link_has_target "${yt_dlp_link}" '../active-generation/yt-dlp' \
      || die 'cannot migrate a partial legacy current runtime layout'
    atomic_symlink '../active-generation/deno' "${deno_link}"
    return
  fi
  if ! ${yt_dlp_present} && ${deno_present}; then
    link_has_target "${deno_link}" '../active-generation/deno' \
      || die 'cannot migrate a partial legacy current runtime layout'
    atomic_symlink '../active-generation/yt-dlp' "${yt_dlp_link}"
    return
  fi

  if link_has_target "${yt_dlp_link}" '../active-generation/yt-dlp' \
    && link_has_target "${deno_link}" '../active-generation/deno'; then
    return
  fi
  [[ -L "${yt_dlp_link}" && -L "${deno_link}" ]] \
    || die 'current runtime entries must be symlinks'

  local yt_dlp_target deno_target fingerprint_line fingerprint generation_name
  yt_dlp_target="$(resolved_release_target "${yt_dlp_link}" yt-dlp yt-dlp)" \
    || die "legacy yt-dlp link does not resolve inside ${RELEASES_ROOT}/yt-dlp"
  deno_target="$(resolved_release_target "${deno_link}" deno deno)" \
    || die "legacy Deno link does not resolve inside ${RELEASES_ROOT}/deno"
  fingerprint_line="$(printf '%s\0%s\0' "${yt_dlp_target}" "${deno_target}" | sha256sum)" \
    || die 'failed to identify the legacy resolver pair'
  fingerprint="${fingerprint_line%% *}"
  generation_name="legacy-${fingerprint}"

  local legacy_release_dir="${RELEASES_ROOT}/${yt_dlp_target#../../releases/}"
  install_yt_dlp_fastpath "${legacy_release_dir%/yt-dlp}"

  install_generation "${generation_name}" "${yt_dlp_target}" "${deno_target}" \
    "${yt_dlp_target}-fast"
  atomic_symlink "generations/${generation_name}" "${ACTIVE_GENERATION_LINK}"
  atomic_symlink '../active-generation/yt-dlp' "${yt_dlp_link}"
  atomic_symlink '../active-generation/deno' "${deno_link}"
  printf 'migrated legacy resolver links to generation %s\n' "${generation_name}"
}

# The fast path link was introduced after the original two-entry layout, so it is
# reconciled separately instead of complicating every migration branch above.
ensure_fastpath_wrapper() {
  local fastpath_link="${CURRENT_ROOT}/yt-dlp-fast"
  if link_has_target "${fastpath_link}" '../active-generation/yt-dlp-fast'; then
    return
  fi
  [[ ! -e "${fastpath_link}" || -L "${fastpath_link}" ]] \
    || die "current runtime fast path is occupied by a non-symlink: ${fastpath_link}"
  atomic_symlink '../active-generation/yt-dlp-fast' "${fastpath_link}"
}

activate_pair_generation() {
  local desired_target
  desired_target="generations/$(pair_generation_name)"
  local previous_target=''
  if [[ -L "${ACTIVE_GENERATION_LINK}" ]]; then
    previous_target="$(readlink -- "${ACTIVE_GENERATION_LINK}")"
  elif [[ -e "${ACTIVE_GENERATION_LINK}" ]]; then
    die "active generation path is occupied by a non-symlink: ${ACTIVE_GENERATION_LINK}"
  fi

  atomic_symlink "${desired_target}" "${ACTIVE_GENERATION_LINK}"
  if (verify_all); then
    return
  fi

  printf 'warning: resolver generation verification failed; restoring previous activation\n' >&2
  if [[ -n "${previous_target}" ]]; then
    atomic_symlink "${previous_target}" "${ACTIVE_GENERATION_LINK}" \
      || die 'failed to restore the previous resolver generation'
  else
    rm -f -- "${ACTIVE_GENERATION_LINK}" \
      || die 'failed to remove the unverified resolver generation activation'
  fi
  die 'new resolver generation was not activated'
}

install_all() {
  require_command uname
  [[ "$(uname -s)" == 'Linux' ]] || die 'the managed resolver runtime supports Linux only'
  case "$(uname -m)" in
    x86_64|amd64) ;;
    *) die 'the pinned Deno runtime currently supports x86_64 Linux only' ;;
  esac

  require_command chmod
  require_command curl
  require_command dirname
  require_command env
  require_command find
  require_command flock
  require_command install
  require_command ln
  require_command mkdir
  require_command mktemp
  require_command mv
  require_command readlink
  require_command rm
  require_command rmdir
  require_command sha256sum
  require_command sort
  require_command timeout
  require_command unzip
  require_command xargs
  PATH="${CHILD_PATH}" require_command python3

  umask 022
  [[ ! -L "${RUNTIME_ROOT}" ]] || die "runtime root must not be a symlink: ${RUNTIME_ROOT}"
  mkdir -p -- "${RUNTIME_ROOT}"
  [[ ! -L "${RUNTIME_ROOT}/.install.lock" ]] \
    || die "install lock path must not be a symlink: ${RUNTIME_ROOT}/.install.lock"
  exec 9>"${RUNTIME_ROOT}/.install.lock"
  flock -n 9 || die 'another resolver runtime installation is already running'
  install_lock_held=true

  [[ ! -L "${RELEASES_ROOT}" && ! -L "${GENERATIONS_ROOT}" \
      && ! -L "${CURRENT_ROOT}" && ! -L "${CACHE_ROOT}" ]] \
    || die 'managed resolver runtime directories must not be symlinks'
  mkdir -p -- \
    "${RELEASES_ROOT}" "${GENERATIONS_ROOT}" "${CURRENT_ROOT}" "${CACHE_ROOT}"
  verify_cache_directory \
    || die "resolver cache directory cannot create, write, and remove files: ${CACHE_ROOT}"

  work_dir="$(mktemp -d "${RUNTIME_ROOT}/.install.XXXXXXXX")"
  install_yt_dlp
  install_yt_dlp_fastpath "$(yt_dlp_release_dir)"
  install_deno
  install_pair_generation
  migrate_current_wrappers
  ensure_fastpath_wrapper
  activate_pair_generation
}

main() {
  [[ $# -eq 1 ]] || {
    usage >&2
    exit 2
  }

  load_lock_file
  case "$1" in
    install) install_all ;;
    verify) verify_all ;;
    -h|--help) usage ;;
    *)
      usage >&2
      exit 2
      ;;
  esac
}

if [[ "${BASH_SOURCE[0]}" == "$0" ]]; then
  main "$@"
fi
