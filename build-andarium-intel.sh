#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Local Intel Mac (x86_64, macOS 26, Xcode 26.6) build script for Andarium
# without Homebrew. Mirrors .github/workflows/release.yml for Andarium only:
#   - host: Intel Mac (x86_64) running macOS 26 with Xcode 26.6
#   - target app: Andarium (no Kernarium)
#   - configuration: Release (not AppStore)
#   - signing: unsigned (no certificate, team, or provisioning profile required)
#   - host dependencies: self-contained under .build/host-tools and
#     .build/gpu-tools-venv (no Homebrew, no sudo)

set -euo pipefail

ROOT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)

OUTPUT_DIR="$ROOT_DIR/dist"
XCODE_APP_OVERRIDE="${XCODE_APP:-}"
JOBS="${JOBS:-}"
FORCE_DOWNLOAD=0
REBUILD_HOST_TOOLS=0

HOST_TOOLS_DIR="$ROOT_DIR/.build/host-tools"
HOST_TOOLS_DOWNLOADS="$HOST_TOOLS_DIR/downloads"
HOST_TOOLS_BUILD="$HOST_TOOLS_DIR/build"
VENV_DIR="$ROOT_DIR/.build/gpu-tools-venv"

# Pinned host build tool versions (built from official upstream sources without Homebrew).
M4_VERSION="1.4.20"
MAKE_VERSION="4.4.1"
BISON_VERSION="3.8.2"
AUTOCONF_VERSION="2.72"
AUTOMAKE_VERSION="1.17"
LIBTOOL_VERSION="2.5.4"
PKGCONF_VERSION="2.4.3"
PYTHON_MINOR="3.12"

# Pinned upstream prebuilts matching .github/workflows/release.yml,
# kernel/mainline-6.18/artifacts/accepted-android-4k.env, and
# android/lineage-24/metadata/accepted-release.env.
UPSTREAM_REPO="imxieyi/Kernarium"
KERNEL_RELEASE="andarium-1.1"
KERNEL_DIR_NAME="android-6.18-arm64-4k-20261119-6.18.60-ca1"
KERNEL_ARCHIVE_NAME="${KERNEL_DIR_NAME}.tar.gz"

SYSTEM_RELEASE="1.0b15-release"
SYSTEM_DIR_NAME="lineage24-mainline6.18-4k-20261115-los24-r28"
SYSTEM_ARCHIVE_NAME="${SYSTEM_DIR_NAME}.tar.gz"

fail()
{
	printf 'build-andarium-intel.sh: error: %s\n' "$*" >&2
	exit 1
}

log()
{
	printf '\n==> %s\n' "$*"
}

usage()
{
	cat <<'EOF'
Usage: ./build-andarium-intel.sh [options]

Builds an unsigned Release IPA of Andarium on an Intel Mac (x86_64) running
macOS 26 with Xcode 26.6, installing all required build tools locally under
.build/ without Homebrew and without sudo.

Matches .github/workflows/release.yml (Andarium only, Release, unsigned).

Options:
  --output-dir PATH      Output directory for Andarium.ipa, dSYM zip, and
                         SHA256SUMS.txt (default: ./dist)
  --xcode PATH           Explicit path to Xcode 26.6 .app bundle
                         (default: auto-detect Xcode 26.6)
  --jobs N               Parallel build jobs (default: hw.ncpu)
  --force-download       Re-download kernel bundle and Android system release r28
                         even if already installed under .build/
  --rebuild-host-tools   Rebuild local host build tools under .build/host-tools
  -h, --help             Show this help message
EOF
}

while [ "$#" -gt 0 ]; do
	case "$1" in
	--output-dir)
		[ "$#" -ge 2 ] || fail "--output-dir requires a value"
		OUTPUT_DIR="$2"
		shift 2
		;;
	--xcode)
		[ "$#" -ge 2 ] || fail "--xcode requires a value"
		XCODE_APP_OVERRIDE="$2"
		shift 2
		;;
	--jobs)
		[ "$#" -ge 2 ] || fail "--jobs requires a positive integer"
		JOBS="$2"
		shift 2
		;;
	--force-download)
		FORCE_DOWNLOAD=1
		shift
		;;
	--rebuild-host-tools)
		REBUILD_HOST_TOOLS=1
		shift
		;;
	-h|--help)
		usage
		exit 0
		;;
	*)
		fail "unknown argument: $1 (see --help)"
		;;
	esac
done

case "$OUTPUT_DIR" in
	/*) ;;
	*) OUTPUT_DIR="$ROOT_DIR/$OUTPUT_DIR" ;;
esac

if [ "$(uname -s)" != "Darwin" ]; then
	fail "this script must be run on macOS 26 (detected: $(uname -s))"
fi

HOST_ARCH="$(uname -m)"
if [ "$HOST_ARCH" != "x86_64" ]; then
	fail "this script targets Intel Mac (x86_64); detected architecture: $HOST_ARCH"
fi

if [ -z "$JOBS" ]; then
	JOBS="$(sysctl -n hw.ncpu 2>/dev/null || printf '4')"
fi
case "$JOBS" in
	''|*[!0-9]*) fail "--jobs must be a positive integer (got: $JOBS)" ;;
esac
[ "$JOBS" -gt 0 ] || fail "--jobs must be a positive integer (got: $JOBS)"

# ---------------------------------------------------------------------------
# 1. Select and verify Xcode 26.6 + iOS 26.x SDK + Metal 4 SDK
# ---------------------------------------------------------------------------
xcode_version_for_dev_dir()
{
	DEVELOPER_DIR="$1" xcodebuild -version 2>/dev/null | awk '/^Xcode / {print $2; exit}'
}

select_xcode()
{
	local candidate=""
	local active_dev_dir=""

	if [ -n "$XCODE_APP_OVERRIDE" ]; then
		if [ -d "$XCODE_APP_OVERRIDE/Contents/Developer" ]; then
			DEVELOPER_DIR="$XCODE_APP_OVERRIDE/Contents/Developer"
		elif [ -d "$XCODE_APP_OVERRIDE" ] && [ -x "$XCODE_APP_OVERRIDE/usr/bin/xcodebuild" ]; then
			DEVELOPER_DIR="$XCODE_APP_OVERRIDE"
		else
			fail "specified Xcode path is invalid: $XCODE_APP_OVERRIDE"
		fi
		export DEVELOPER_DIR
		return 0
	fi

	if [ -n "${DEVELOPER_DIR:-}" ] && [ -d "$DEVELOPER_DIR" ]; then
		export DEVELOPER_DIR
		return 0
	fi

	active_dev_dir="$(xcode-select -p 2>/dev/null || true)"
	for candidate in \
		"/Applications/Xcode_26.6.app/Contents/Developer" \
		"$active_dev_dir" \
		"/Applications/Xcode.app/Contents/Developer"
	do
		[ -n "$candidate" ] && [ -d "$candidate" ] || continue
		if [ "$(xcode_version_for_dev_dir "$candidate")" = "26.6" ]; then
			DEVELOPER_DIR="$candidate"
			export DEVELOPER_DIR
			return 0
		fi
	done

	for candidate in \
		"/Applications/Xcode_26.6.app/Contents/Developer" \
		"/Applications/Xcode.app/Contents/Developer" \
		"$active_dev_dir"
	do
		if [ -n "$candidate" ] && [ -d "$candidate" ]; then
			DEVELOPER_DIR="$candidate"
			export DEVELOPER_DIR
			return 0
		fi
	done

	ls -1 /Applications 2>/dev/null | grep '^Xcode' >&2 || true
	fail "neither /Applications/Xcode_26.6.app nor /Applications/Xcode.app was found"
}

log "Selecting and verifying Xcode 26.6 (Intel Mac x86_64)"
select_xcode
printf 'DEVELOPER_DIR=%s\n' "$DEVELOPER_DIR"
xcodebuild -version

XCODE_VERSION="$(xcodebuild -version | awk '/^Xcode / {print $2; exit}')"
if [ "$XCODE_VERSION" != "26.6" ]; then
	ls -1 /Applications 2>/dev/null | grep '^Xcode' >&2 || true
	fail "expected Xcode 26.6, got ${XCODE_VERSION:-unknown} (pass --xcode /Applications/Xcode_26.6.app if installed elsewhere)"
fi

IOS_SDK_VERSION="$(xcrun --sdk iphoneos --show-sdk-version)"
printf 'iOS SDK version: %s\n' "$IOS_SDK_VERSION"
case "$IOS_SDK_VERSION" in
	26.*) ;;
	*)
		fail "expected iOS SDK 26.x (26.5 for Xcode 26.6), got ${IOS_SDK_VERSION:-unknown}"
		;;
esac

MACOS_SDK_PATH="$(xcrun --sdk macosx --show-sdk-path)"
METAL4_HEADER="$MACOS_SDK_PATH/System/Library/Frameworks/Metal.framework/Headers/MTL4CommandQueue.h"
if [ ! -f "$METAL4_HEADER" ]; then
	fail "Metal 4 SDK header not found: $METAL4_HEADER"
fi
printf 'Metal 4 SDK header: %s\n' "$METAL4_HEADER"

if ! xcrun -f metal >/dev/null 2>&1; then
	printf 'MetalToolchain not found; attempting download...\n'
	xcodebuild -downloadComponent MetalToolchain || true
fi

HOST_CC="$(xcrun --sdk macosx --find clang)"
HOST_CXX="$(xcrun --sdk macosx --find clang++)"
SYS_MAKE="$(xcrun --sdk macosx --find make 2>/dev/null || command -v make || true)"
[ -n "$SYS_MAKE" ] || fail "make was not found in Xcode toolchain or PATH"

# ---------------------------------------------------------------------------
# 2. Verify Git identity (required by dependencies/prepare.sh patch replay)
# ---------------------------------------------------------------------------
if ! git var GIT_COMMITTER_IDENT >/dev/null 2>&1; then
	fail "Git user.name/user.email are not configured; configure them first (needed when dependencies/prepare.sh replays patch series):
  git config --global user.name \"Your Name\"
  git config --global user.email \"you@example.com\""
fi

# ---------------------------------------------------------------------------
# 3. Helpers for downloading and building local host tools (zero Homebrew)
# ---------------------------------------------------------------------------
download_url()
{
	local destination="$1"
	shift
	local tmp_file="${destination}.part"
	local url=""

	mkdir -p "$(dirname "$destination")"
	for url in "$@"; do
		rm -f "$tmp_file"
		printf 'Downloading %s...\n' "$url"
		if curl -fL --retry 3 --retry-delay 2 --progress-bar -o "$tmp_file" "$url"; then
			mv -f "$tmp_file" "$destination"
			return 0
		fi
		rm -f "$tmp_file"
	done
	return 1
}

python_is_usable()
{
	local py="$1"
	[ -x "$py" ] || return 1
	case "$py" in
		/usr/local/Cellar/*|/usr/local/opt/*|/opt/homebrew/*) return 1 ;;
	esac
	"$py" -c 'import sys, ssl, venv; raise SystemExit(0 if sys.version_info >= (3, 11) else 1)' >/dev/null 2>&1
}

ensure_python311_plus()
{
	local candidate=""
	local standalone_py="$HOST_TOOLS_DIR/python/bin/python3"

	if [ "$REBUILD_HOST_TOOLS" -eq 0 ] && python_is_usable "$standalone_py"; then
		BOOTSTRAP_PYTHON="$standalone_py"
		return 0
	fi

	for candidate in \
		"/Library/Frameworks/Python.framework/Versions/3.14/bin/python3" \
		"/Library/Frameworks/Python.framework/Versions/3.13/bin/python3" \
		"/Library/Frameworks/Python.framework/Versions/3.12/bin/python3" \
		"/Library/Frameworks/Python.framework/Versions/3.11/bin/python3" \
		"$(command -v python3 2>/dev/null || true)"
	do
		if [ -n "$candidate" ] && python_is_usable "$candidate"; then
			BOOTSTRAP_PYTHON="$candidate"
			return 0
		fi
	done

	log "Installing standalone Python ${PYTHON_MINOR} for Intel Mac (x86_64, no Homebrew)"
	local meta_json="$HOST_TOOLS_DOWNLOADS/python-standalone-latest.json"
	local sha_file="$HOST_TOOLS_DOWNLOADS/python-standalone-SHA256SUMS"
	download_url "$meta_json" \
		"https://raw.githubusercontent.com/astral-sh/python-build-standalone/latest-release/latest-release.json" ||
		fail "failed to fetch python-build-standalone release metadata"

	local asset_prefix=""
	asset_prefix="$(sed -n 's/.*"asset_url_prefix"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "$meta_json" | head -n 1)"
	[ -n "$asset_prefix" ] || fail "failed to parse asset_url_prefix from $meta_json"

	download_url "$sha_file" "${asset_prefix}/SHA256SUMS" ||
		fail "failed to fetch python-build-standalone SHA256SUMS"

	local asset_line=""
	asset_line="$(awk -v ver="$PYTHON_MINOR" '
		$2 ~ ("^cpython-" ver "\\.[0-9]+\\+.*-x86_64-apple-darwin-install_only_stripped\\.tar\\.gz$") { print; exit }
	' "$sha_file")"
	if [ -z "$asset_line" ]; then
		asset_line="$(awk -v ver="$PYTHON_MINOR" '
			$2 ~ ("^cpython-" ver "\\.[0-9]+\\+.*-x86_64-apple-darwin-install_only\\.tar\\.gz$") { print; exit }
		' "$sha_file")"
	fi
	[ -n "$asset_line" ] || fail "could not find x86_64-apple-darwin Python ${PYTHON_MINOR} asset in SHA256SUMS"

	local expected_sha=""
	local asset_name=""
	expected_sha="$(printf '%s\n' "$asset_line" | awk '{print $1}')"
	asset_name="$(printf '%s\n' "$asset_line" | awk '{print $2}')"

	local archive="$HOST_TOOLS_DOWNLOADS/$asset_name"
	if [ "$REBUILD_HOST_TOOLS" -eq 1 ] || [ ! -f "$archive" ]; then
		download_url "$archive" "${asset_prefix}/${asset_name}" ||
			fail "failed to download $asset_name"
	fi

	local actual_sha=""
	actual_sha="$(shasum -a 256 "$archive" | awk '{print $1}')"
	if [ "$actual_sha" != "$expected_sha" ]; then
		rm -f "$archive"
		fail "SHA-256 mismatch for $asset_name (expected $expected_sha, got $actual_sha)"
	fi

	local unpack_dir="$HOST_TOOLS_BUILD/python-unpack"
	rm -rf "$unpack_dir" "$HOST_TOOLS_DIR/python"
	mkdir -p "$unpack_dir"
	tar -xzf "$archive" -C "$unpack_dir"
	[ -x "$unpack_dir/python/bin/python3" ] || fail "standalone Python archive did not contain python/bin/python3"
	mv "$unpack_dir/python" "$HOST_TOOLS_DIR/python"
	rm -rf "$unpack_dir"

	python_is_usable "$standalone_py" || fail "installed standalone Python failed verification: $standalone_py"
	BOOTSTRAP_PYTHON="$standalone_py"
}

build_gnu_autotools_package()
{
	local name="$1"
	local version="$2"
	local archive_ext="$3"
	local check_bin="$4"
	shift 4

	if [ "$REBUILD_HOST_TOOLS" -eq 0 ] && [ -x "$HOST_TOOLS_DIR/bin/$check_bin" ]; then
		printf 'Reusing %s (%s)\n' "$name" "$HOST_TOOLS_DIR/bin/$check_bin"
		return 0
	fi

	local archive_name="${name}-${version}.${archive_ext}"
	local archive="$HOST_TOOLS_DOWNLOADS/$archive_name"
	if [ ! -f "$archive" ]; then
		download_url "$archive" \
			"https://ftpmirror.gnu.org/gnu/${name}/${archive_name}" \
			"https://ftp.gnu.org/gnu/${name}/${archive_name}" ||
			fail "failed to download $archive_name"
	fi

	printf 'Building %s %s into %s...\n' "$name" "$version" "$HOST_TOOLS_DIR"
	local work="$HOST_TOOLS_BUILD/${name}-${version}"
	rm -rf "$work"
	mkdir -p "$work"
	tar -xf "$archive" -C "$work"

	local src_dir="$work/${name}-${version}"
	[ -d "$src_dir" ] || fail "expected extracted directory not found: $src_dir"

	local host_cppflags="-isysroot $MACOS_SDK_PATH"
	local host_cflags="-arch x86_64 -isysroot $MACOS_SDK_PATH -O2 -Wno-error -Wno-error=implicit-function-declaration -Wno-error=int-conversion -Wno-error=incompatible-function-pointer-types"
	local host_ldflags="-arch x86_64 -isysroot $MACOS_SDK_PATH"
	local m4_bin=""
	if [ -x "$HOST_TOOLS_DIR/bin/m4" ]; then
		m4_bin="$HOST_TOOLS_DIR/bin/m4"
	fi

	(
		CDPATH= cd -- "$src_dir"
		if [ -n "$m4_bin" ]; then
			export M4="$m4_bin"
		fi
		env \
			SDKROOT="$MACOS_SDK_PATH" \
			CC="$HOST_CC" \
			CXX="$HOST_CXX" \
			CPPFLAGS="$host_cppflags" \
			CFLAGS="$host_cflags" \
			CXXFLAGS="$host_cflags" \
			LDFLAGS="$host_ldflags" \
			ac_cv_type_socklen_t=yes \
			./configure \
				--prefix="$HOST_TOOLS_DIR" \
				--disable-dependency-tracking \
				"$@"
		env SDKROOT="$MACOS_SDK_PATH" "$SYS_MAKE" -j "$JOBS"
		env SDKROOT="$MACOS_SDK_PATH" "$SYS_MAKE" install
	)
	rm -rf "$work"
	[ -x "$HOST_TOOLS_DIR/bin/$check_bin" ] || fail "$name build did not install $HOST_TOOLS_DIR/bin/$check_bin"
}

build_pkgconf()
{
	if [ "$REBUILD_HOST_TOOLS" -eq 0 ] && [ -x "$HOST_TOOLS_DIR/bin/pkg-config" ]; then
		printf 'Reusing pkgconf (%s)\n' "$HOST_TOOLS_DIR/bin/pkg-config"
		return 0
	fi

	local archive_xz="$HOST_TOOLS_DOWNLOADS/pkgconf-${PKGCONF_VERSION}.tar.xz"
	local archive_gz="$HOST_TOOLS_DOWNLOADS/pkgconf-${PKGCONF_VERSION}.tar.gz"
	local archive=""

	if [ -f "$archive_xz" ]; then
		archive="$archive_xz"
	elif [ -f "$archive_gz" ]; then
		archive="$archive_gz"
	elif download_url "$archive_xz" "https://distfiles.ariadne.space/pkgconf/pkgconf-${PKGCONF_VERSION}.tar.xz"; then
		archive="$archive_xz"
	elif download_url "$archive_gz" "https://github.com/pkgconf/pkgconf/archive/refs/tags/pkgconf-${PKGCONF_VERSION}.tar.gz"; then
		archive="$archive_gz"
	else
		fail "failed to download pkgconf ${PKGCONF_VERSION}"
	fi

	printf 'Building pkgconf %s (static) into %s...\n' "$PKGCONF_VERSION" "$HOST_TOOLS_DIR"
	local work="$HOST_TOOLS_BUILD/pkgconf-${PKGCONF_VERSION}"
	rm -rf "$work"
	mkdir -p "$work/src"
	tar -xf "$archive" -C "$work/src" --strip-components=1

	env \
		CC="$HOST_CC" \
		CFLAGS="-arch x86_64 -isysroot $MACOS_SDK_PATH -O2" \
		LDFLAGS="-arch x86_64 -isysroot $MACOS_SDK_PATH" \
		SDKROOT="$MACOS_SDK_PATH" \
		"$VENV_DIR/bin/meson" setup "$work/build" "$work/src" \
			--prefix="$HOST_TOOLS_DIR" \
			--buildtype=release \
			--default-library=static
	"$VENV_DIR/bin/ninja" -C "$work/build" -j "$JOBS"
	"$VENV_DIR/bin/ninja" -C "$work/build" install
	ln -sf pkgconf "$HOST_TOOLS_DIR/bin/pkg-config"
	rm -rf "$work"
	[ -x "$HOST_TOOLS_DIR/bin/pkg-config" ] || fail "pkgconf build did not install $HOST_TOOLS_DIR/bin/pkg-config"
}

# ---------------------------------------------------------------------------
# 4. Bootstrap Python >= 3.11 + venv (CMake, Ninja, Meson, Mako, PyYAML)
# ---------------------------------------------------------------------------
mkdir -p "$HOST_TOOLS_DIR/bin" "$HOST_TOOLS_DOWNLOADS" "$HOST_TOOLS_BUILD"

if [ "$REBUILD_HOST_TOOLS" -eq 1 ]; then
	rm -rf "$HOST_TOOLS_DIR/bin" "$HOST_TOOLS_DIR/lib" "$HOST_TOOLS_DIR/share" "$HOST_TOOLS_DIR/include" "$VENV_DIR"
	mkdir -p "$HOST_TOOLS_DIR/bin"
fi

log "Ensuring Python >= 3.11 (no Homebrew)"
BOOTSTRAP_PYTHON=""
ensure_python311_plus
printf 'Using Python: %s (%s)\n' "$BOOTSTRAP_PYTHON" "$("$BOOTSTRAP_PYTHON" --version)"

log "Setting up Python virtual environment (.build/gpu-tools-venv) with CMake, Ninja, Meson"
if [ ! -x "$VENV_DIR/bin/python3" ] || ! python_is_usable "$VENV_DIR/bin/python3"; then
	rm -rf "$VENV_DIR"
	"$BOOTSTRAP_PYTHON" -m venv "$VENV_DIR"
fi

if [ ! -x "$VENV_DIR/bin/cmake" ] \
	|| [ ! -x "$VENV_DIR/bin/ninja" ] \
	|| [ ! -x "$VENV_DIR/bin/meson" ] \
	|| ! "$VENV_DIR/bin/python3" -c 'import mako, packaging, yaml' >/dev/null 2>&1
then
	"$VENV_DIR/bin/pip" install --upgrade pip
	"$VENV_DIR/bin/pip" install "cmake>=3.27" ninja meson mako packaging pyyaml
else
	printf 'Reusing existing virtual environment at %s\n' "$VENV_DIR"
fi

# Put venv and local host tools ahead of system paths; never consult Homebrew.
export VIRTUAL_ENV="$VENV_DIR"
export PATH="$VENV_DIR/bin:$HOST_TOOLS_DIR/bin:$PATH"
export UML_MESA_PYTHON="$VENV_DIR/bin/python3"

# Ensure flex is reachable on PATH even when only Xcode (no standalone CLT) is installed.
if ! command -v flex >/dev/null 2>&1; then
	XCODE_FLEX="$(xcrun --sdk macosx --find flex 2>/dev/null || true)"
	[ -n "$XCODE_FLEX" ] || fail "flex was not found in PATH or Xcode toolchain"
	ln -sf "$XCODE_FLEX" "$HOST_TOOLS_DIR/bin/flex"
fi

# ---------------------------------------------------------------------------
# 5. Build self-contained native host tools under .build/host-tools (no Homebrew)
# ---------------------------------------------------------------------------
log "Ensuring local host build tools under .build/host-tools (no Homebrew)"
build_pkgconf
build_gnu_autotools_package m4 "$M4_VERSION" tar.xz m4
build_gnu_autotools_package make "$MAKE_VERSION" tar.gz make --disable-nls
ln -sf make "$HOST_TOOLS_DIR/bin/gmake"
build_gnu_autotools_package bison "$BISON_VERSION" tar.xz bison --disable-nls
build_gnu_autotools_package autoconf "$AUTOCONF_VERSION" tar.xz autoconf
build_gnu_autotools_package automake "$AUTOMAKE_VERSION" tar.xz automake
build_gnu_autotools_package libtool "$LIBTOOL_VERSION" tar.xz libtoolize
ln -sf libtoolize "$HOST_TOOLS_DIR/bin/glibtoolize"
ln -sf libtool "$HOST_TOOLS_DIR/bin/glibtool"

# Sanity check resolved tool locations and versions.
printf 'Resolved build tools:\n'
printf '  python3:    %s (%s)\n' "$(command -v python3)" "$(python3 --version)"
printf '  cmake:      %s (%s)\n' "$(command -v cmake)" "$(cmake --version | head -n 1)"
printf '  ninja:      %s (%s)\n' "$(command -v ninja)" "$(ninja --version)"
printf '  meson:      %s (%s)\n' "$(command -v meson)" "$(meson --version)"
printf '  pkg-config: %s (%s)\n' "$(command -v pkg-config)" "$(pkg-config --version)"
printf '  bison:      %s (%s)\n' "$(command -v bison)" "$(bison --version | head -n 1)"
printf '  flex:       %s (%s)\n' "$(command -v flex)" "$(flex --version | head -n 1)"
printf '  make:       %s (%s)\n' "$(command -v make)" "$(make --version | head -n 1)"
printf '  autoreconf: %s (%s)\n' "$(command -v autoreconf)" "$(autoreconf --version | head -n 1)"

export UML_APPLE_GPU_DEPENDENCY_JOBS="$JOBS"
export UML_IOS_NETWORK_DEPENDENCY_JOBS="$JOBS"
export UML_IOS_STORAGE_DEPENDENCY_JOBS="$JOBS"
export UML_IOS_ZSTD_DEPENDENCY_JOBS="$JOBS"

# ---------------------------------------------------------------------------
# 6. Configure unsigned local signing file if missing (never overwrites existing)
# ---------------------------------------------------------------------------
log "Preparing unsigned Release configuration"
mkdir -p "$ROOT_DIR/GuestHost/Config"
if [ ! -f "$ROOT_DIR/GuestHost/Config/Signing.local.xcconfig" ]; then
	printf 'DEVELOPMENT_TEAM = \n' > "$ROOT_DIR/GuestHost/Config/Signing.local.xcconfig"
	printf 'Created unsigned GuestHost/Config/Signing.local.xcconfig (empty DEVELOPMENT_TEAM).\n'
else
	printf 'Keeping existing GuestHost/Config/Signing.local.xcconfig (xcodebuild will still build unsigned).\n'
fi

# ---------------------------------------------------------------------------
# 7. Fetch and install accepted Android prebuilts (kernel + system image r28)
# ---------------------------------------------------------------------------
download_release_asset()
{
	local tag="$1"
	local filename="$2"
	local destination="$3"
	local url="https://github.com/${UPSTREAM_REPO}/releases/download/${tag}/${filename}"

	if download_url "$destination" "$url"; then
		return 0
	fi

	if command -v gh >/dev/null 2>&1; then
		printf 'curl failed; trying gh release download...\n'
		gh release download "$tag" --repo "$UPSTREAM_REPO" --pattern "$filename" --dir "$(dirname "$destination")" --clobber
		return 0
	fi

	fail "failed to download $filename from $url"
}

log "Ensuring accepted Android kernel bundle and system release r28"
DOWNLOAD_DIR="$ROOT_DIR/.build/downloads"
EXTRACT_DIR="$DOWNLOAD_DIR/extracted"
KERNEL_ARTIFACTS_DIR="$ROOT_DIR/.build/kernel/artifacts"
EXPECTED_KERNEL_DIR="$KERNEL_ARTIFACTS_DIR/$KERNEL_DIR_NAME"
INSTALLED_RELEASE="$ROOT_DIR/.build/android/releases/$SYSTEM_DIR_NAME"

mkdir -p "$DOWNLOAD_DIR" "$EXTRACT_DIR" "$KERNEL_ARTIFACTS_DIR" "$ROOT_DIR/.build/android/releases"

if [ "$FORCE_DOWNLOAD" -eq 1 ] || [ ! -d "$EXPECTED_KERNEL_DIR" ] || [ -z "$(ls -A "$EXPECTED_KERNEL_DIR" 2>/dev/null || true)" ]; then
	KERNEL_ARCHIVE="$DOWNLOAD_DIR/$KERNEL_ARCHIVE_NAME"
	if [ "$FORCE_DOWNLOAD" -eq 1 ] || [ ! -f "$KERNEL_ARCHIVE" ]; then
		download_release_asset "$KERNEL_RELEASE" "$KERNEL_ARCHIVE_NAME" "$KERNEL_ARCHIVE"
	fi
	tar -tzf "$KERNEL_ARCHIVE" >/dev/null || fail "corrupted kernel archive: $KERNEL_ARCHIVE"
	rm -rf "$EXPECTED_KERNEL_DIR"
	tar -xzf "$KERNEL_ARCHIVE" -C "$KERNEL_ARTIFACTS_DIR"
	[ -d "$EXPECTED_KERNEL_DIR" ] || fail "expected kernel directory not found after extraction: $EXPECTED_KERNEL_DIR"
fi
printf 'Verified accepted kernel bundle: %s\n' "$EXPECTED_KERNEL_DIR"

if [ "$FORCE_DOWNLOAD" -eq 1 ] || [ ! -f "$INSTALLED_RELEASE/release-manifest.json" ] || [ ! -s "$INSTALLED_RELEASE/guest/system.img" ]; then
	SYSTEM_ARCHIVE="$DOWNLOAD_DIR/$SYSTEM_ARCHIVE_NAME"
	SYSTEM_SOURCE="$EXTRACT_DIR/$SYSTEM_DIR_NAME"
	if [ "$FORCE_DOWNLOAD" -eq 1 ] || [ ! -f "$SYSTEM_ARCHIVE" ]; then
		download_release_asset "$SYSTEM_RELEASE" "$SYSTEM_ARCHIVE_NAME" "$SYSTEM_ARCHIVE"
	fi
	tar -tzf "$SYSTEM_ARCHIVE" >/dev/null || fail "corrupted Android system archive: $SYSTEM_ARCHIVE"
	rm -rf "$SYSTEM_SOURCE"
	tar -xzf "$SYSTEM_ARCHIVE" -C "$EXTRACT_DIR"
	[ -f "$SYSTEM_SOURCE/release-manifest.json" ] || fail "missing release-manifest.json in $SYSTEM_SOURCE"

	printf 'Installing and verifying accepted Android release r28...\n'
	python3 "$ROOT_DIR/android/lineage-24/tools/install-release.py" --source "$SYSTEM_SOURCE"
	[ -f "$INSTALLED_RELEASE/release-manifest.json" ] || fail "installed release manifest missing: $INSTALLED_RELEASE"
	[ -s "$INSTALLED_RELEASE/guest/system.img" ] || fail "installed system.img missing or empty: $INSTALLED_RELEASE"
fi
printf 'Verified installed system release: %s\n' "$INSTALLED_RELEASE"

# ---------------------------------------------------------------------------
# 8. Build and package unsigned Andarium.ipa (Release only, no Kernarium)
# ---------------------------------------------------------------------------
log "Building Andarium (Release, unsigned, without Kernarium)"
chmod +x "$ROOT_DIR/scripts/build-ipa.sh"

(
	CDPATH= cd -- "$ROOT_DIR"
	"$ROOT_DIR/scripts/build-ipa.sh" \
		--app Andarium \
		--configuration Release \
		--output-dir "$OUTPUT_DIR"
)

log "Done"
printf 'IPA:       %s\n' "$OUTPUT_DIR/Andarium.ipa"
if [ -f "$OUTPUT_DIR/Andarium.dSYM.zip" ]; then
	printf 'dSYM:      %s\n' "$OUTPUT_DIR/Andarium.dSYM.zip"
fi
if [ -f "$OUTPUT_DIR/SHA256SUMS.txt" ]; then
	printf 'Checksums: %s\n' "$OUTPUT_DIR/SHA256SUMS.txt"
fi
