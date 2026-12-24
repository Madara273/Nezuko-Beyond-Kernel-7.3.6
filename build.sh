#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# build.sh - Android 6.12 kernel build script for Canoe
# Adapted from Sakura.MTX-OP9-Pro/build.sh by Madara273
# Semi-automatic script suitable for use in Ubuntu, Debian, Kali and NetHunter
# Author: Madara273 <ravenhoxs@gmail.com>
# ----------------------------------------------------------------------------

# ---- Define colors (real ESC via $'...') ----
GREEN=$'\033[0;32m'
RED=$'\033[0;31m'
YELLOW=$'\033[1;33m'
PURPLE=$'\033[0;35m'
PINK=$'\033[38;5;206m'
CYAN=$'\033[0;36m'
BLUE=$'\033[0;34m'
DARK_GREY=$'\033[0;90m'
NC=$'\033[0m'            # reset

# ---- Kernel and output directories ----
KERNEL_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
HOST_ROOT="$(cd -- "${HOME:?HOME must be set}" && pwd)" || exit 1
BUILD_ROOT="${CANOE_BUILD_ROOT:-$(dirname "$KERNEL_DIR")/Nezuko}"
TOOLCHAIN_DIR="$(dirname "$KERNEL_DIR")/Madara-Built"
SYSTEM_PATH="$PATH"

# ---- Device and configuration ----
TARGET_DEVICE="OP612DL1"
TARGET_OUT="$BUILD_ROOT/out/native"
THREAD="${CANOE_JOBS:-$(nproc --all)}"
BUILD_TOOLS_CHECKED=0
DEFCONFIG_PATH="arch/arm64/configs"
DEFCONFIG_NAME="nezuko-canoe_defconfig"
DEFAULT_BUILD_USER="Madara273"
DEFAULT_BUILD_HOST="Kali_GNU/Linux-2026.2"
PROMPT_TIMEOUT=5

# ---- Compiler settings shared by System and Neutron Clang ----
TARGET_ARCH="arm64"
TARGET_SUBARCH="arm64"
TARGET_CC="clang"
TARGET_HOSTCC="clang"
TARGET_LD="ld.lld"
TARGET_LLVM="1"
TARGET_LLVM_IAS="1"

# ---- Neutron Clang release ----
NEUTRON_RELEASE="06092026"
NEUTRON_CHECKSUM="531083928c8e37f6b31e324dbfd0b5a8323f989b1c57ff2c1368b889b5b1bd30"

# ---- Signing files ----
SIGNER_DIR="$BUILD_ROOT/.sakura"
KEYSTORE="$SIGNER_DIR/keystore.p12"
PASSFILE="$SIGNER_DIR/.store_pass"
ALIASFILE="$SIGNER_DIR/.alias"
ROOTCA_KEY="$SIGNER_DIR/rootCA.key"
ROOTCA_CERT="$SIGNER_DIR/rootCA.pem"
TENZO_KEY="$SIGNER_DIR/tenzo.key"
TENZO_CERT="$SIGNER_DIR/tenzo.crt"
P12_FILE="$SIGNER_DIR/tenzo.p12"
CSR_FILE="$SIGNER_DIR/tenzo.csr"

# ---- Timezone ----
export TZ=Europe/Kiev

# ---- Terminal colors and host information ----
# Choose a random color for terminal output.
random_color() {
	local colors=($GREEN $RED $YELLOW $PURPLE $BLUE)
	local random_index=$((RANDOM % ${#colors[@]}))
	echo -e "${colors[$random_index]}"
}

# Print a heading for the next build step.
print_stage() {
	printf '\n%s------------------------------\n %s\n------------------------------%s\n' \
		"$YELLOW" "$1" "$NC"
}

# Show the host operating system and kernel.
show_system_info() {
	. /etc/os-release 2>/dev/null || { NAME=$(uname -s); VERSION_ID=$(uname -r); }
	printf '\n%s━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━\n' "$(random_color)"
	printf '    - OS: %s %s\n' "$NAME" "$VERSION_ID"
	printf '    - Kernel: %s\n' "$(uname -r)"
	printf '━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━%s\n\n' "$NC"
}

# Print the Nezuko banner.
ascii_art_logo() {
	echo -e "
$(random_color)********************************NEZUKO********************************${NC}
$(random_color) ______ ______ _______ _______ _______ _______ ___ ___ ______ _______ ${NC}
$(random_color)|   __ \   __ \       |_     _|       |_     _|   |   |   __ \    ___|${NC}
$(random_color)|    __/      <   -   | |   | |   -   | |   |  \     /|    __/    ___|${NC}
$(random_color)|___|  |___|__|_______| |___| |_______| |___|   |___| |___|  |_______|${NC}
"
}

# ---- Build identity and compiler selection ----
# Set the build identity, compiler choice and number of jobs.
configure_build() {
	local compiler_choice

	printf '%sEnter KBUILD_USER:%s\n' "$PURPLE" "$NC"
	read -r -t "$PROMPT_TIMEOUT" -p "KBUILD_USER: " KBUILD_USER
	KBUILD_USER="${KBUILD_USER:-$DEFAULT_BUILD_USER}"
	printf '%s%s%s\n' "$GREEN" "$KBUILD_USER" "$NC"

	printf '%sEnter KBUILD_HOST:%s\n' "$PURPLE" "$NC"
	read -r -t "$PROMPT_TIMEOUT" -p "KBUILD_HOST: " KBUILD_HOST
	KBUILD_HOST="${KBUILD_HOST:-$DEFAULT_BUILD_HOST}"
	printf '%s%s%s\n' "$GREEN" "$KBUILD_HOST" "$NC"

	[[ -n "${CANOE_COMPILER:-}" ]] || {
		printf '\n%sChoose your weapon for compilation:%s\n' "$YELLOW" "$NC"
		printf '%s1.👉 SYSTEM CLANG (default)%s\n' "$PINK" "$NC"
		printf '%s2.👉 NEUTRON CLANG%s\n' "$GREEN" "$NC"
		read -r -t "$PROMPT_TIMEOUT" -p "Compiler [1]: " compiler_choice
		case "${compiler_choice:-1}" in
			1) CANOE_COMPILER=system ;;
			2) CANOE_COMPILER=neutron ;;
			*) printf '%sInvalid compiler choice: %s%s\n' "$RED" "$compiler_choice" "$NC" >&2; return 1 ;;
		esac
	}
	export CANOE_COMPILER

	THREAD="${1:-${CANOE_JOBS:-$(nproc --all)}}"
	[[ "$THREAD" =~ ^[1-9][0-9]*$ ]] || {
		printf '%sJobs must be a positive integer: %s%s\n' "$RED" "$THREAD" "$NC" >&2
		return 1
	}

	export KBUILD_BUILD_USER="$KBUILD_USER" KBUILD_BUILD_HOST="$KBUILD_HOST"
	export KBUILD_BUILD_VERSION=1
	export KBUILD_BUILD_TIMESTAMP="${KBUILD_BUILD_TIMESTAMP:-$(date -u)}"
	export SOURCE_DATE_EPOCH="$(git log -1 --format=%ct 2>/dev/null || date +%s)"
	local path_map="-fdebug-prefix-map=$HOST_ROOT=. -fmacro-prefix-map=$HOST_ROOT=. -ffile-prefix-map=$HOST_ROOT=."
	export KCFLAGS="$path_map -fdiagnostics-color=never"
	export KCPPFLAGS="$path_map"
	export KBUILD_GENDWARFKSYMS_STABLE=1
}

# Show the selected toolchain, output paths and current commit.
display_build_info() {
	printf '%s***************Nezuko-Kernel**************%s\n' "$PURPLE" "$NC"
	printf '%s\n' "PRODUCT: canoe ($TARGET_DEVICE)" "USER: $KBUILD_USER" "HOST: $KBUILD_HOST"
	printf 'SUBLEVEL: %s\n' "$(awk '/^SUBLEVEL =/ {print $3}' Makefile)"
	printf 'DEFCONFIG: %s\n' "$DEFCONFIG_NAME"
	printf '%s***************Device-Builder**************%s\n' "$PURPLE" "$NC"
	printf 'BUILD_DEVICE: %s\n' "${PRETTY_NAME:-${NAME:-$(uname -s)}}"
	printf 'Compiler: %s\n' "$("$TARGET_CC" --version | head -n 1)"
	printf 'Linker: %s\n' "$("$TARGET_LD" --version | head -n 1)"
	printf 'Core count: %s\n' "$(nproc --all)"
	printf 'Build jobs: %s\n' "$THREAD"
	printf 'Build Date: %s\n' "$(date '+%Y-%m-%d %H:%M')"
	printf 'Output: %s\n' "$BUILD_ROOT/out"
	printf '%s*************last commit details***********%s\n' "$PURPLE" "$NC"
	printf 'Branch: %s\n' "$(git branch --show-current)"
	printf 'Last commit (name): %s\n' "$(git log -1 --pretty=format:%s)"
	printf 'Last commit (hash): %s\n' "$(git rev-parse HEAD)"
	printf '%s*******************************************%s\n' "$PURPLE" "$NC"
}

# Read the menu choice and run the selected action.
choose_action() {
	local choice

	while true; do
		printf '\n%sChoose an action:%s\n' "$YELLOW" "$NC"
		printf '%s1.👉 Install necessary packages%s\n' "$GREEN" "$NC"
		printf '%s2.👉 Start kernel compilation (default)%s\n' "$GREEN" "$NC"
		printf '%s3.👉 Exit program%s\n' "$GREEN" "$NC"

		choice=""
		read -r -t "$PROMPT_TIMEOUT" -p "Enter the action number (1/2/3) [2]: " choice || choice=2
		case "${choice:-2}" in
			1) install_packages || return $? ;;
			2) compile_kernel; return $? ;;
			3) return 0 ;;
			*) printf '%sInvalid choice. Please enter 1, 2, or 3.%s\n' "$RED" "$NC" ;;
		esac
	done
}

# ---- Build dependencies ----
# Install the host tools needed to build and package the kernel.
install_packages() {
        local -a packages
        local aosp_tools="https://android.googlesource.com/kernel/prebuilts/build-tools/+/refs/heads/main/linux-x86"

        echo -e "${YELLOW}Starting package installation...${NC}"

        packages=(bc bison make zstd clang llvm lld flex openssl e2fsprogs erofs-utils lz4 git curl wget)

        [[ -f /etc/arch-release ]] && {
                packages+=(rust rust-src rust-bindgen pahole jdk-openjdk patchelf)
                sudo pacman -S --needed --noconfirm "${packages[@]}" || return $?

                echo -e "${YELLOW}Installing Android host tools...${NC}"

                sudo mkdir -p /usr/local/bin /usr/local/lib/aosp || return $?

                (
                        set -o pipefail

                        curl -fsSL "${aosp_tools}/bin/mkbootfs?format=TEXT" |
                                base64 -d |
                                sudo tee /usr/local/bin/mkbootfs >/dev/null || exit $?

                        curl -fsSL "${aosp_tools}/bin/mkfs.erofs?format=TEXT" |
                                base64 -d |
                                sudo tee /usr/local/bin/mkfs.erofs >/dev/null || exit $?

                        curl -fsSL "${aosp_tools}/lib64/libc++.so?format=TEXT" |
                                base64 -d |
                                sudo tee /usr/local/lib/aosp/libc++.so >/dev/null || exit $?
                ) || return $?

                sudo chmod 755 /usr/local/bin/{mkbootfs,mkfs.erofs} || return $?
                sudo chmod 644 /usr/local/lib/aosp/libc++.so || return $?

                sudo patchelf --set-rpath /usr/local/lib/aosp /usr/local/bin/mkbootfs || return $?

                /usr/local/bin/mkfs.erofs --help 2>&1 | grep -q -- '--file-contexts' || return 1

                hash -r

        } || {
                packages+=(libssl-dev rustc rust-src bindgen dwarves libclang-dev default-jdk)
                sudo apt-get install -y "${packages[@]}" || return $?
        }

        echo -e "${GREEN}Necessary packages successfully installed.${NC}"
}

# ---- Selected LLVM toolchain ----
# Download and verify the pinned Neutron Clang release if needed.
setup_neutron_clang() {
	local toolchain_dir="$1"
	local release="$NEUTRON_RELEASE"
	local checksum="$NEUTRON_CHECKSUM"
	local asset="neutron-clang-$release.tar.zst"
	local stage

	[[ -x "$toolchain_dir/NEUTRON/bin/clang" ]] &&
	[[ -x "$toolchain_dir/NEUTRON/bin/ld.lld" ]] &&
	[[ -f "$toolchain_dir/NEUTRON/.release" ]] &&
	[[ "$(cat "$toolchain_dir/NEUTRON/.release")" == "$release" ]] &&
	"$toolchain_dir/NEUTRON/bin/clang" --version >/dev/null &&
	"$toolchain_dir/NEUTRON/bin/ld.lld" --version >/dev/null && return 0

	echo -e "${GREEN}Downloading Neutron Clang $release...${NC}"
	stage=$(mktemp -d "$toolchain_dir/.neutron-clang.XXXXXX") || return 1
	curl -fL --retry 3 \
		"https://github.com/Neutron-Toolchains/clang-build-catalogue/releases/download/$release/$asset" \
		-o "$stage/$asset" || {
		echo -e "${RED}Error downloading Neutron Clang!${NC}"
		rm -rf "$stage"
		return 1
	}

	printf '%s  %s\n' "$checksum" "$stage/$asset" | sha256sum --check --status || {
		echo -e "${RED}Neutron Clang archive checksum mismatch!${NC}"
		rm -rf "$stage"
		return 1
	}

	mkdir -p "$stage/install" || { rm -rf "$stage"; return 1; }
	tar --zstd -xf "$stage/$asset" -C "$stage/install" --strip-components=1 &&
	[[ -x "$stage/install/bin/clang" ]] &&
	[[ -x "$stage/install/bin/ld.lld" ]] &&
	"$stage/install/bin/clang" --version >/dev/null &&
	"$stage/install/bin/ld.lld" --version >/dev/null || {
		echo -e "${RED}Error extracting or validating Neutron Clang!${NC}"
		rm -rf "$stage"
		return 1
	}
	printf '%s\n' "$release" > "$stage/install/.release" || { rm -rf "$stage"; return 1; }

	# Preserve the existing compiler until the replacement is ready.
	[[ ! -e "$toolchain_dir/NEUTRON" ]] || {
		mv "$toolchain_dir/NEUTRON" "$stage/previous" || { rm -rf "$stage"; return 1; }
	}
	mv "$stage/install" "$toolchain_dir/NEUTRON" || {
		[[ ! -e "$stage/previous" ]] || mv "$stage/previous" "$toolchain_dir/NEUTRON" || {
			echo "Previous Neutron Clang preserved at $stage/previous"
			return 1
		}
		rm -rf "$stage"
		return 1
	}
	rm -rf "$stage"
}

# Select the compiler and export the kernel toolchain settings.
setup_compiler() {
	case "${CANOE_COMPILER:-system}" in
		system) ;;
		neutron)
			mkdir -p "$TOOLCHAIN_DIR" || return 1
			setup_neutron_clang "$TOOLCHAIN_DIR" || return 1
			[[ "${PATH%%:*}" == "$TOOLCHAIN_DIR/NEUTRON/bin" ]] ||
				export PATH="$TOOLCHAIN_DIR/NEUTRON/bin:$PATH"
			;;
		*) printf '%sUnknown CANOE_COMPILER: %s (use system or neutron)%s\n' "$RED" "$CANOE_COMPILER" "$NC" >&2; return 1 ;;
	esac
	export ARCH="$TARGET_ARCH"
	export SUBARCH="$TARGET_SUBARCH"
	export CC="$TARGET_CC"
	export HOSTCC="$TARGET_HOSTCC"
	export LD="$TARGET_LD"
	export LLVM="$TARGET_LLVM"
	export LLVM_IAS="$TARGET_LLVM_IAS"
}

# Check build tools and locate Rust sources when Rust is enabled.
check_tools() {
	print_stage "Checking build tools..."
	export PATH="$SYSTEM_PATH"
	setup_compiler || return 1
	for tool in make "$TARGET_CC" "$TARGET_HOSTCC" "$TARGET_LD" llvm-ar llvm-nm llvm-objcopy llvm-objdump llvm-readelf llvm-strip pahole git openssl keytool jarsigner sha256sum python3 rsync modinfo e2fsck cpio unpack_bootimg mkbootimg; do
		command -v "$tool" >/dev/null 2>&1 || { echo "Missing tool: $tool" >&2; return 1; }
	done
	grep -qx CONFIG_RUST=y "$DEFCONFIG_PATH/$DEFCONFIG_NAME" && {
		for tool in rustc rustdoc bindgen llvm-config; do
			command -v "$tool" >/dev/null 2>&1 || { echo "Missing tool: $tool" >&2; return 1; }
		done
		local rust_src
		rust_src="${CANOE_RUST_LIB_SRC:-${RUST_LIB_SRC:-}}"
		[[ -n "$rust_src" ]] || {
			rust_src="$(rustc --print sysroot)/lib/rustlib/src/rust/library"
			[[ -d "$rust_src" ]] || rust_src="$BUILD_ROOT/toolchains/rust-src-system/extracted/usr/lib/rustlib/src/rust/library"
		}
		[[ -d "$rust_src" ]] || { echo "Rust source library missing; install rust-src or set CANOE_RUST_LIB_SRC" >&2; return 1; }
		export RUST_LIB_SRC="$rust_src"
		export RUSTC="$(command -v rustc)"
		export RUSTDOC="$(command -v rustdoc)"
		export BINDGEN="$(command -v bindgen)"
		local libclang
		libclang="${CANOE_LIBCLANG_PATH:-${LIBCLANG_PATH:-$(llvm-config --libdir)}}"
		[[ -e "$libclang/libclang.so" ]] || { echo "libclang.so missing in $libclang; set CANOE_LIBCLANG_PATH" >&2; return 1; }
		export LIBCLANG_PATH="$libclang"
		echo -e "${GREEN}Rust: $(rustc --version)${NC}"
	}
	export PAHOLE="$(command -v pahole)"
	package_images --check-tools || return 1
	echo -e "${GREEN}Compiler: $("$TARGET_CC" --version | head -1)${NC}"
	BUILD_TOOLS_CHECKED=1
}

# ---- Native make configuration and compilation ----
# Run make with the selected output directory, toolchain and job count.
kernel_make() {
	local -a make_args=(
		"O=$TARGET_OUT"
		"ARCH=$TARGET_ARCH"
		"LLVM=$TARGET_LLVM"
		"LLVM_IAS=$TARGET_LLVM_IAS"
		"CC=$TARGET_CC"
		"HOSTCC=$TARGET_HOSTCC"
		"LD=$TARGET_LD"
		"LOCALVERSION="
		"-j$THREAD"
	)
	# CLANG_AUTOFDO_PROFILE selects another sample profile, an empty value none.
	local profile="${CLANG_AUTOFDO_PROFILE-$KERNEL_DIR/gki/aarch64/afdo/kernel.afdo}"
	if [[ -n "$profile" ]]; then
		[[ -r "$profile" ]] || {
			printf '%sCannot read the AutoFDO profile: %s%s\n' "$RED" "$profile" "$NC" >&2
			return 1
		}
		make_args+=("CLANG_AUTOFDO_PROFILE=$(realpath -- "$profile")")
	fi
	(
		unset KCONFIG_EXT_PREFIX KCONFIG_CONFIG KBUILD_EXTMOD KBUILD_EXTRA_SYMBOLS
		export KBUILD_BUILD_USER="${KBUILD_BUILD_USER:-Madara}"
		export KBUILD_BUILD_HOST="${KBUILD_BUILD_HOST:-Nezuko}"
		export KBUILD_BUILD_VERSION="${KBUILD_BUILD_VERSION:-1}"
		export KBUILD_GENDWARFKSYMS_STABLE=1
		make -C "$KERNEL_DIR" "${make_args[@]}" "$@"
	)
}

# Generate the kernel configuration and check Rust support if enabled.
make_defconfig() {
	print_stage "Preparing kernel configuration..."
	kernel_make "$DEFCONFIG_NAME" || return 1
	! grep -qx CONFIG_RUST=y "$TARGET_OUT/.config" || kernel_make rustavailable || return 1
}

# Generate the UAPI headers needed by KernelSU preinit.
prepare_ksu_headers() {
	grep -Eq '^CONFIG_KSU=[ym]$' "$TARGET_OUT/.config" || return 0
	printf '%sPreparing UAPI headers for KernelSU preinit...%s\n' "$DARK_GREY" "$NC"
	(
		set -o pipefail
		kernel_make headers 2>&1 |
			while IFS= read -r line || [[ -n "$line" ]]; do
				printf '%s%s%s\n' "$DARK_GREY" "$line" "$NC"
			done
	) || return 1
	[[ -f "$TARGET_OUT/usr/include/linux/unistd.h" ]] || {
		printf '%sKernelSU preinit UAPI headers were not generated.%s\n' "$RED" "$NC" >&2
		return 1
	}
}

# Build the kernel, modules and device tree images.
build_kernel() {
	prepare_ksu_headers || return 1
	print_stage "Building kernel, modules and device trees..."
	kernel_make Image modules dtb dtb.img dtbo.img
}

# Print build options and image packaging options.
show_build_help() {
	printf 'Usage: ./build.sh [jobs]\n'
	printf '       ./build.sh --module-images [build options] [packaging options]\n\n'
	printf 'Build options:\n'
	printf '  --jobs COUNT        Parallel make jobs\n'
	printf '  --package-only      Package the existing build\n'
	printf '  --build-only        Build and validate modules without packaging\n\n'
	python3 -B "$KERNEL_DIR/scripts/build_module_images.py" --help
}

# Read build options, compile if needed and run the requested packaging step.
build_and_package() {
	local package_only=0 inventory_only=0 check_only=0
	local stage_message="Packaging and verifying partition images..."
	local -a package_args=()

	while [[ $# -gt 0 ]]; do
		case "$1" in
			--package-only) package_only=1; shift ;;
			--build-only) inventory_only=1; shift ;;
			--check-tools) check_only=1; shift ;;
			--jobs|--build-output)
				[[ $# -ge 2 && "$2" != --* ]] || { printf 'Missing value for %s\n' "$1" >&2; return 1; }
				[[ "$1" == --jobs ]] && THREAD="$2" || TARGET_OUT="$2"
				shift 2
				;;
			--jobs=*) THREAD="${1#*=}"; shift ;;
			--build-output=*) TARGET_OUT="${1#*=}"; shift ;;
			--output|--keys|--module-layout|--anykernel)
				[[ $# -ge 2 && "$2" != --* ]] || { printf 'Missing value for %s\n' "$1" >&2; return 1; }
				package_args+=("$1" "$2")
				shift 2
				;;
			--output=*|--keys=*|--module-layout=*|--anykernel=*) package_args+=("$1"); shift ;;
			--help|-h) show_build_help; return $? ;;
			*) printf 'Unknown build option: %s\n' "$1" >&2; return 1 ;;
		esac
	done

	[[ "$THREAD" =~ ^[1-9][0-9]*$ ]] || { printf 'Jobs must be a positive integer: %s\n' "$THREAD" >&2; return 1; }
	setup_compiler || return 1
	[[ "$check_only" == 1 ]] && {
		package_images --check-tools "${package_args[@]}"
		return $?
	}
	[[ "$package_only" == 1 ]] || {
		[[ "$BUILD_TOOLS_CHECKED" == 1 ]] || check_tools || return 1
		make_defconfig || return 1
		build_kernel || return 1
	}
	[[ "$inventory_only" == 1 ]] && {
		package_args+=(--inventory-only)
		stage_message="Validating compiled module inventory..."
	}
	print_stage "$stage_message"
	package_images "${package_args[@]}"
}

# ---- Native build and colored log ----
# Pass the kernel output and options to the Python image packager.
package_images() {
	python3 -u -B "$KERNEL_DIR/scripts/build_module_images.py" \
		--build-output "$TARGET_OUT" \
		--output "$BUILD_ROOT/out/module-images" "$@"
}

# Add elapsed time and colors to output and optionally save a plain log.
build_log() {
	local started=$SECONDS elapsed line color stamp
	while IFS= read -r line || [[ -n "$line" ]]; do
		elapsed=$((SECONDS - started))
		printf -v stamp '%02d:%02d:%02d' "$((elapsed / 3600))" "$((elapsed / 60 % 60))" "$((elapsed % 60))"
		color=$GREEN
		[[ "${line,,}" == *warning* ]] && color=$PURPLE
		[[ "${line,,}" == *error* || "${line,,}" == *failed* || "$line" == *Traceback* ]] && color=$RED
		printf '%s%s %s%s%s\n' "$BLUE" "$stamp" "$color" "$line" "$NC"
		[[ -z "${1:-}" ]] || printf '%s %s\n' "$stamp" "$line" >> "$1" || return 1
	done
}

# Run the build with logging and return any build or logging failure.
run_module_build() {
	local log_file=$1 started=$SECONDS elapsed status
	shift
	[[ -z "$log_file" ]] || : > "$log_file" || return 1
	build_and_package "$@" 2>&1 | build_log "$log_file"
	local -a pipeline_status=("${PIPESTATUS[@]}")
	elapsed=$((SECONDS - started))
	status=0
	[[ "${pipeline_status[0]}" == 0 && "${pipeline_status[1]}" == 0 ]] || status=1
	printf '\033[%smBuild %s in %dh %dm %ds\033[0m\n' \
		"$([[ $status == 0 ]] && printf '0;32' || printf '0;31')" \
		"$([[ $status == 0 ]] && printf completed || printf failed)" \
		"$((elapsed / 3600))" "$((elapsed / 60 % 60))" "$((elapsed % 60))"
	return "$status"
}

# ---- Archive signing identity ----
# Create the archive signing identity if a keystore does not exist.
generate_secure_keystore() {
	[[ -f "$KEYSTORE" ]] && echo -e "${GREEN}✔ Keystore already exists: $KEYSTORE${NC}" && return

	echo -e "${YELLOW}Creating new keystore and full trust chain...${NC}"

	mkdir -p "$SIGNER_DIR" && chmod 700 "$SIGNER_DIR"

	PASS=$(openssl rand -hex 18)
	UNIQUE_ID=$(date +%Y%m%d_%H%M%S)
	KEYALIAS="tenzoKey_${UNIQUE_ID}"

	echo "$PASS" > "$PASSFILE"
	echo "$KEYALIAS" > "$ALIASFILE"
	chmod 600 "$PASSFILE" "$ALIASFILE"

	echo -e "${CYAN}Generating root CA...${NC}" &&
	openssl genrsa -out "$ROOTCA_KEY" 4096 &&
	openssl req -x509 -new -nodes -key "$ROOTCA_KEY" -sha256 -days 9125 \
		-out "$ROOTCA_CERT" -subj "/CN=Tenzo Root CA/O=Madara273/C=UA" ||
	{ echo -e "${RED}✘ Root CA generation failed${NC}"; return 1; }

	echo -e "${CYAN}Generating Tenzo keypair and CSR...${NC}" &&
	openssl genrsa -out "$TENZO_KEY" 4096 &&
	openssl req -new -key "$TENZO_KEY" -out "$CSR_FILE" \
		-subj "/CN=Tenzo, OU=Root, O=Madara273, L=UA, ST=Ukraine, C=UA" ||
	{ echo -e "${RED}✘ Keypair or CSR failed${NC}"; return 1; }

	openssl x509 -req -in "$CSR_FILE" -CA "$ROOTCA_CERT" -CAkey "$ROOTCA_KEY" \
		-CAcreateserial -out "$TENZO_CERT" -sha256 -days 365 || \
	{ echo -e "${RED}✘ Signing failed${NC}"; return 1; }

	echo -e "${CYAN}Exporting to PKCS#12...${NC}" &&
	openssl pkcs12 -export \
		-inkey "$TENZO_KEY" \
		-in "$TENZO_CERT" \
		-certfile "$ROOTCA_CERT" \
		-out "$P12_FILE" \
		-password pass:"$PASS" \
		-name "$KEYALIAS" ||
	{ echo -e "${RED}✘ PKCS#12 export failed${NC}"; return 1; }

	keytool -importkeystore \
		-srckeystore "$P12_FILE" -srcstoretype PKCS12 -srcstorepass "$PASS" \
		-destkeystore "$KEYSTORE" -deststoretype PKCS12 -deststorepass "$PASS" \
		-alias "$KEYALIAS" -noprompt || \
	{ echo -e "${RED}✘ PKCS12 import failed${NC}"; return 1; }

	keytool -importcert -trustcacerts -alias "rootCA_${UNIQUE_ID}" -file "$ROOTCA_CERT" \
		-keystore "$KEYSTORE" -storepass "$PASS" -noprompt ||
	{ echo -e "${RED}✘ Failed to add rootCA to keystore${NC}"; return 1; }

	# Keep this signing key local; never modify the host Java truststore.
	echo -e "${GREEN}✔ Keystore created: $KEYSTORE${NC}"
	show_fingerprint
}

# Display the SHA256 fingerprint of the archive signing certificate.
show_fingerprint() {
	[[ -f "$KEYSTORE" && -f "$PASSFILE" && -f "$ALIASFILE" ]] &&
	{
		PASS=$(cat "$PASSFILE")
		KEYALIAS=$(cat "$ALIASFILE")
		echo -e "${CYAN}SHA256 Fingerprint:${NC}"
		keytool -list -v -keystore "$KEYSTORE" -storepass "$PASS" -alias "$KEYALIAS" 2>/dev/null | grep "SHA256:"
	} || {
		echo -e "${RED}✘ Cannot display fingerprint. Keystore or data missing.${NC}"
	}
}

# ---- Changelog and build summary ----
# Save the latest commit messages alongside the build output.
create_changelog() {
	local changelog="$BUILD_ROOT/out/changelog.txt"
	git log -n 200 --pretty=format:"- %h - %s (%an)" > "$changelog" || return 1
	printf '%sChangelog saved to %s%s\n' "$GREEN" "$changelog" "$NC"
}

# Show the kernel release, module count, archive path and checksum.
display_kernel_version_info() {
	local checksum archive rust_version="disabled"
	printf '%s===================END_BUILD=================%s\n' "$GREEN" "$NC"
	display_build_info
	printf 'Kernel release: %s\n' "$(cat "$TARGET_OUT/include/config/kernel.release")"
	printf 'CONFIG_LOCALVERSION: %s\n' "$(sed -n 's/^CONFIG_LOCALVERSION=//p' "$TARGET_OUT/.config")"
	grep -qx CONFIG_RUST=y "$TARGET_OUT/.config" && rust_version="$(rustc --version)"
	printf 'Rust: %s\n' "$rust_version"
	printf 'Modules: %s\n' "$(wc -l < "$TARGET_OUT/modules.order")"
	read -r checksum archive < <(awk '$2 ~ /\.zip$/ {print; exit}' "$BUILD_ROOT/out/module-images/SHA256SUMS") && {
		printf 'Archive: %s\n' "$(realpath "$BUILD_ROOT/out/module-images/$archive")"
		printf 'SHA256: %s\n' "$checksum"
	}
	printf 'Build log: %s\n' "$BUILD_ROOT/out/build-full.log"
	printf '%s**********************************************%s\n' "$PURPLE" "$NC"
}

# ---- Kernel compilation ----
# Run the full build, image packaging and archive signing process.
compile_kernel() {
	trap 'echo -e "${RED}Build interrupted!${NC}"; exit 1' INT TERM
	ascii_art_logo
	check_tools || return 1
	display_build_info
	generate_secure_keystore || return 1
	mkdir -p "$BUILD_ROOT/out" || return 1
	create_changelog || return 1
	local log_file="$BUILD_ROOT/out/build-full.log"
	print_stage "Building kernel and partition images..."
	echo -e "${GREEN}Full build log: $log_file${NC}"
	run_module_build "$log_file" \
		--jobs "$THREAD" \
		--build-output "$BUILD_ROOT/out/native" \
		--output "$BUILD_ROOT/out/module-images" \
		--keys "$SIGNER_DIR" || {
		echo -e "${RED}Full build failed. See $log_file${NC}" >&2
		return 1
	}
	echo -e "${GREEN}Kernel, modules, device trees and signed flashable ZIP verified successfully.${NC}"
	display_kernel_version_info
}

# ---- Run the requested action ----
cd "$KERNEL_DIR" || exit 1

[[ "${1:-}" == --help || "${1:-}" == -h ]] && {
	show_build_help
	exit $?
}

[[ "${1:-}" == "--wlan-stock" || "${1:-}" == "--module-images" ]] && {
	shift
	run_module_build "" "$@"
	exit $?
}

show_system_info
configure_build "${1:-}" || exit $?

case "${CANOE_ACTION:-menu}" in
	menu) choose_action || exit $? ;;
	check) check_tools || exit $? ;;
	build) compile_kernel || exit $? ;;
	*) printf '%sUnknown CANOE_ACTION: %s%s\n' "$RED" "$CANOE_ACTION" "$NC" >&2; exit 1 ;;
esac

printf '%sDone.%s\n' "$GREEN" "$NC"
