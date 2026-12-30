#!/usr/bin/env bash
# Copyright 2010-2025 Google LLC
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

set -eo pipefail

function help() {
  local -r NAME=$(basename "$0")
  local -r BOLD="\e[1m"
  local -r RESET="\e[0m"
  local -r help=$(cat << EOF
${BOLD}NAME${RESET}
\t$NAME - Publish delivery using an ${BOLD}Ubuntu 18.04 LTS docker image${RESET}.
${BOLD}SYNOPSIS${RESET}
\t$NAME [-h|--help] [java|python]
${BOLD}DESCRIPTION${RESET}
\tPublish Google OR-Tools deliveries.
\tYou ${BOLD}MUST${RESET} define the following variables before running this script:
\t* ORTOOLS_TOKEN: secret use to decrypt key to sign Java package (required for java).

${BOLD}OPTIONS${RESET}
\t-h --help: display this help text
\tjava: publish the Java runtime packages
\tpython: publish all Pyhon packages

${BOLD}EXAMPLES${RESET}
Using export to define the ${BOLD}ORTOOLS_TOKEN${RESET} env and only publishing the Java packages:
export ORTOOLS_TOKEN=SECRET
$0 java

note: the 'export ...' should be placed in your bashrc to avoid any leak
of the secret in your bash history
EOF
)
  echo -e "$help"
}

function assert_defined(){
  if [[ -z "${!1}" ]]; then
    >&2 echo "Variable '${1}' must be defined"
    exit 1
  fi
}

function log() {
  echo "$@" | tee -a "${ROOT_DIR}/publish.log"
}

# shellcheck disable=SC2329
function publish_delivery() {
  assert_defined ARCH
  assert_defined ORTOOLS_IMG
  assert_defined ORTOOLS_BRANCH
  assert_defined ORTOOLS_SHA1
  assert_defined DOCKERFILE

  assert_defined ORTOOLS_DELIVERY

  local -a SECRET_ARGS=()
  case "${ORTOOLS_DELIVERY}" in
    java)
      assert_defined ORTOOLS_TOKEN
      log "ORTOOLS_TOKEN: FOUND"
      SECRET_ARGS+=(--secret "id=ortools_token,env=ORTOOLS_TOKEN")
      ;;
  esac

  # Enable docker over QEMU support
  if [[ ${ARCH} != "arm64" && ${ARCH} != "aarch64" ]]; then
    docker run --rm --privileged multiarch/qemu-user-static --reset -p yes
  fi
  cd "${RELEASE_DIR}" || exit 2

  log -n "Remove previous docker image..."
  docker image rm -f "${ORTOOLS_IMG}":"publish_${ORTOOLS_DELIVERY}" 2>/dev/null
  log "DONE"

  # Publish delivery
  log -n "Build ${ORTOOLS_IMG}:publish_${ORTOOLS_DELIVERY}..."
  docker buildx build --platform linux/arm64 \
    --tag "${ORTOOLS_IMG}":"publish_${ORTOOLS_DELIVERY}" \
    --build-arg ORTOOLS_GIT_BRANCH="${ORTOOLS_BRANCH}" \
    --build-arg ORTOOLS_GIT_SHA1="${ORTOOLS_SHA1}" \
    "${SECRET_ARGS[@]}" \
    --build-arg ORTOOLS_DELIVERY="${ORTOOLS_DELIVERY}" \
    --target=publish \
    -f "${DOCKERFILE}" .
  log "DONE"
}

# Java publish
# shellcheck disable=SC2329
function publish_java() {
  local -r ORTOOLS_DELIVERY=java
  publish_delivery
}

# Python publish
# shellcheck disable=SC2329
function publish_python() {
  local -r ORTOOLS_DELIVERY=python
  publish_delivery
}

# Main
function main() {
  case ${1} in
    -h | --help | help)
      help; exit ;;
  esac

  local -r ROOT_DIR="$(cd -P -- "$(dirname -- "$0")/../.." && pwd -P)"
  log "ROOT_DIR: '${ROOT_DIR}'"

  local -r ARCH=$(uname -m)
  log "ARCH: '${ARCH}'"
  local -r OS=$(uname -s)
  log "OS: '${OS}'"

  # shellcheck source=/dev/null
  source "${ROOT_DIR}/Version.txt"
  assert_defined OR_TOOLS_MAJOR
  assert_defined OR_TOOLS_MINOR
  log "ORTOOLS_VERSION: '${OR_TOOLS_MAJOR}.${OR_TOOLS_MINOR}'"

  local -r ORTOOLS_BRANCH=$(git rev-parse --abbrev-ref HEAD)
  log "ORTOOLS_BRANCH: '${ORTOOLS_BRANCH}'"
  local -r ORTOOLS_SHA1=$(git rev-parse --verify HEAD)
  log "ORTOOLS_SHA1: '${ORTOOLS_SHA1}'"

  local -r RELEASE_DIR="$(cd -P -- "$(dirname -- "$0")" && pwd -P)"
  log "RELEASE_DIR: '${RELEASE_DIR}'"

  local -r DOCKERFILE="arm64.Dockerfile"
  log "DOCKERFILE: '${DOCKERFILE}'"
  local -r ORTOOLS_IMG="ortools/manylinux_delivery_arm64"
  log "ORTOOLS_IMG: '${ORTOOLS_IMG}'"

  mkdir -p "${ROOT_DIR}/export"

  case ${1} in
    java|python)
      "publish_$1"
      exit ;;
    *)
      >&2 echo "Target '${1}' unknown"
      exit 1
  esac
}

main "${1:-help}"

