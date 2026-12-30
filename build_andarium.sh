#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Local macOS 26 build script for Andarium on Xcode 26.6.
# Mirrors .github/workflows/release.yml for Andarium only:
#   - target app: Andarium (no Kernarium)
#   - configuration: Release (not AppStore)
#   - signing: unsigned (no certificate, team, or provisioning profile required)

set -euo pipefail

ROOT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)

OUTPUT_DIR="$ROOT_DIR/dist"
XCODE_APP_OVERRIDE="${XCODE_APP:-}"
SKIP_BREW=0
FORCE_DOWNLOAD=0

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
	printf 'build_andarium.sh: error: %s\n' "$*" >&2
	exit 1
}

log()
{
	printf '\n==> %s\n' "$*"
}

usage()
{
	cat <<'EOF'
Usage: ./build_andarium.sh [options]

Builds an unsigned Release IPA of Andarium on macOS 26 with Xcode 26.6,
matching .github/workflows/release.yml (Andarium only, Release, unsigned).

Options:
  --output-dir PATH    Output directory for Andarium.ipa, dSYM zip, and SHA256SUMS.txt
                       (default: ./dist)
  --xcode PATH         Explicit path to Xcode 26.6 .app bundle
                       (default: auto-detect Xcode 26.6)
  --skip-brew          Do not invoke 'brew install' for missing build tools
  --force-download     Re-download kernel bundle and Android system release r28
                       even if already installed under .build/
  -h, --help           Show this help message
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
	--skip-brew)
		SKIP_BREW=1
		shift
		;;
	--force-download)
		FORCE_DOWNLOAD=1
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

	# Prefer an explicit Xcode_26.6.app, then active xcode-select, then Xcode.app,
	# choosing the first one that reports version 26.6.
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

	# Fallback to any existing candidate so the version check below reports clearly.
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

log "Selecting and verifying Xcode 26.6"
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

METAL4_HEADER="$(xcrun --sdk macosx --show-sdk-path)/System/Library/Frameworks/Metal.framework/Headers/MTL4CommandQueue.h"
if [ ! -f "$METAL4_HEADER" ]; then
	fail "Metal 4 SDK header not found: $METAL4_HEADER"
fi
printf 'Metal 4 SDK header: %s\n' "$METAL4_HEADER"

if ! xcrun -f metal >/dev/null 2>&1; then
	printf 'MetalToolchain not found; attempting download...\n'
	xcodebuild -downloadComponent MetalToolchain || true
fi

# ---------------------------------------------------------------------------
# 2. Verify Git identity (required by dependencies/prepare.sh patch replay)
# ---------------------------------------------------------------------------
if ! git var GIT_COMMITTER_IDENT >/dev/null 2>&1; then
	fail "Git user.name/user.email are not configured; configure them first (needed when dependencies/prepare.sh replays patch series):
  git config --global user.name \"Your Name\"
  git config --global user.email \"you@example.com\""
fi

# ---------------------------------------------------------------------------
# 3. Check/install Homebrew build tools and configure PATH
# ---------------------------------------------------------------------------
log "Checking Homebrew build tools"
if ! command -v brew >/dev/null 2>&1; then
	if [ -x /opt/homebrew/bin/brew ]; then
		eval "$(/opt/homebrew/bin/brew shellenv)"
	elif [ -x /usr/local/bin/brew ]; then
		eval "$(/usr/local/bin/brew shellenv)"
	fi
fi

BREW_FORMULAS=(
	cmake
	ninja
	meson
	pkg-config
	make
	autoconf
	automake
	libtool
	gettext
	bison
	flex
	gperf
)

if command -v brew >/dev/null 2>&1; then
	BREW_PREFIX="$(brew --prefix)"
	if [ "$SKIP_BREW" -eq 0 ]; then
		MISSING_FORMULAS=()
		for formula in "${BREW_FORMULAS[@]}"; do
			if ! brew list --formula "$formula" >/dev/null 2>&1; then
				MISSING_FORMULAS+=("$formula")
			fi
		done
		if [ "${#MISSING_FORMULAS[@]}" -gt 0 ]; then
			printf 'Installing missing Homebrew formulas: %s\n' "${MISSING_FORMULAS[*]}"
			brew install "${MISSING_FORMULAS[@]}"
		else
			printf 'All required Homebrew formulas are already installed.\n'
		fi
	fi

	for tool_dir in \
		"$BREW_PREFIX/bin" \
		"$BREW_PREFIX/opt/libtool/libexec/gnubin" \
		"$BREW_PREFIX/opt/make/libexec/gnubin" \
		"$BREW_PREFIX/opt/flex/bin" \
		"$BREW_PREFIX/opt/gettext/bin" \
		"$BREW_PREFIX/opt/bison/bin"
	do
		if [ -d "$tool_dir" ]; then
			PATH="$tool_dir:$PATH"
		fi
	done
	export PATH
elif [ "$SKIP_BREW" -eq 0 ]; then
	fail "Homebrew is required to install missing build tools (or install them manually and rerun with --skip-brew)"
fi

# ---------------------------------------------------------------------------
# 4. Setup Python virtual environment for Meson and GPU tools
# ---------------------------------------------------------------------------
log "Setting up Python virtual environment (.build/gpu-tools-venv)"
VENV_DIR="$ROOT_DIR/.build/gpu-tools-venv"
if [ ! -x "$VENV_DIR/bin/python3" ]; then
	python3 -m venv "$VENV_DIR"
fi

if [ ! -x "$VENV_DIR/bin/meson" ] || ! "$VENV_DIR/bin/python3" -c 'import mako, packaging, yaml' >/dev/null 2>&1; then
	"$VENV_DIR/bin/pip" install --upgrade pip
	"$VENV_DIR/bin/pip" install meson ninja mako packaging pyyaml
else
	printf 'Reusing existing virtual environment at %s\n' "$VENV_DIR"
fi

export PATH="$VENV_DIR/bin:$PATH"
export UML_MESA_PYTHON="$VENV_DIR/bin/python3"

# ---------------------------------------------------------------------------
# 5. Configure unsigned local signing file if missing (never overwrites existing)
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
# 6. Fetch and install accepted Android prebuilts (kernel + system image r28)
# ---------------------------------------------------------------------------
download_release_asset()
{
	local tag="$1"
	local filename="$2"
	local destination="$3"
	local tmp_file="${destination}.part"
	local url="https://github.com/${UPSTREAM_REPO}/releases/download/${tag}/${filename}"

	rm -f "$tmp_file"
	printf 'Downloading %s...\n' "$url"
	if curl -fL --retry 3 --retry-delay 2 --progress-bar -o "$tmp_file" "$url"; then
		mv -f "$tmp_file" "$destination"
		return 0
	fi
	rm -f "$tmp_file"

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
# 7. Build and package unsigned Andarium.ipa (Release only, no Kernarium)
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
