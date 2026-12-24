#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Author: Madara273 <ravenhoxs@gmail.com>
"""Package Canoe images from a native kernel build or Bazel distribution."""

import argparse
import hashlib
import json
import os
import shutil
import struct
import subprocess
import tempfile
import zipfile
from pathlib import Path

from build_utils import capture, run, rust_enabled, write_json
from module_elf import elf_symbols
from stage_our_modules import (
	module_partition,
	native_inventory,
	native_metadata,
	native_modules,
	stage_native_modules,
)

# Build defaults.
KERNEL_ROOT = Path(__file__).resolve().parents[1]
USER_HOME = Path.home()
DEFAULT_BUILD_OUTPUT = USER_HOME / "Nezuko/out/native"
DEFAULT_IMAGE_OUTPUT = USER_HOME / "Nezuko/out/module-images"
DEFAULT_KEYS = USER_HOME / ".sakura"
DEFAULT_MODULE_LAYOUT = Path(__file__).resolve().parent / "modules"

# AnyKernel sources and package contents.
ANYKERNEL_BRANCH = "Nezuko"
ANYKERNEL_REPOSITORY = "https://github.com/Madara273/AnyKernel3.git"
TEMPLATE_PARTITIONS = ("vendor_boot", "vendor_dlkm", "system_dlkm")
PACKAGE_FILES = ("Image", "vendor_boot.img", "vendor_dlkm.img", "system_dlkm.img", "dtbo.img")
PACKAGE_EXCLUDES = ("dtb", "dtb.img", "module-templates.rst")
BOOT_ARTIFACTS = ("Image", "dtb", "dtb.img", "dtbo.img")
FILESYSTEM_TIMESTAMP = "1735689600"
MODULE_SIGNATURE_MARKER = b"~Module signature appended~\n"

# Host image tools.
SYSTEM_TOOL_PATH = "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
IMAGE_TOOLS = (
	"mke2fs", "e2fsdroid", "mkfs.erofs", "fsck.erofs",
	"mkbootfs", "lz4", "e2fsck", "resize2fs",
	"debugfs", "cpio", "unpack_bootimg", "mkbootimg",
)

# Original OOS image parameters and partition capacities.
PARTITION_CAPACITIES = {
	"vendor_boot": 100663296,
	"vendor_dlkm": 148860928,
	"system_dlkm": 14786560,
	"dtbo": 25165824,
}
VENDOR_BOOT_HEADER_VERSION = 4
VENDOR_BOOT_HEADER_SIZE = 2128
VENDOR_BOOT_PAGE_SIZE = 4096
VENDOR_BOOT_BASE = 0
VENDOR_BOOT_KERNEL_OFFSET = 0x8000
VENDOR_BOOT_RAMDISK_OFFSET = 0x1000000
VENDOR_BOOT_TAGS_OFFSET = 0x100
VENDOR_BOOT_DTB_OFFSET = 0x1F00000
VENDOR_RAMDISK_ENTRY_SIZE = 108
VENDOR_BOOT_CMDLINE = (
	"video=vfb:640x400,bpp=32,memsize=3072000 log_buf_len=2M nosoftlockup "
	"console=ttynull qcom_geni_serial.con_enabled=0 bootconfig buildvariant=user"
)
VENDOR_BOOTCONFIG = (
	"androidboot.hardware=qcom",
	"androidboot.memcg=1",
	"androidboot.usbcontroller=a600000.dwc3",
	"androidboot.load_modules_parallel=true",
	"androidboot.hypervisor.protected_vm.supported=true",
	"androidboot.hypervisor.version=gunyah",
	"androidboot.vendor.qspa=true",
	"androidboot.serialconsole=0",
)

# Locate the host tools used to build and inspect partition images.
def resolve_image_tools():
	search = os.pathsep.join(filter(None, (SYSTEM_TOOL_PATH, os.environ.get("PATH", ""))))
	tools = {name: shutil.which(name, path=search) for name in IMAGE_TOOLS}
	missing = [name for name, path in tools.items() if path is None]
	if missing:
		raise RuntimeError(
			"Missing system image tools: "
			+ ", ".join(missing)
			+ ". Install e2fsprogs, erofs-utils, lz4 and Android host tools."
		)
	return {name: Path(path).resolve() for name, path in tools.items()}

# Calculate a file's SHA256 checksum.
def digest(path):
	with path.open("rb") as stream:
		return hashlib.file_digest(stream, "sha256").hexdigest()

# Prepare AnyKernel sources and restore missing device templates.
def prepare_anykernel(anykernel):
	if not anykernel.exists():
		run(
			"git", "clone",
			"--depth", "1",
			"--branch", ANYKERNEL_BRANCH,
			ANYKERNEL_REPOSITORY, anykernel,
		)
	if not (anykernel / ".git").exists():
		raise RuntimeError("AnyKernel must be a Git checkout: " + str(anykernel))
	missing = [part for part in TEMPLATE_PARTITIONS if not (anykernel / part).exists()]
	if missing:
		# Restore missing templates from the AnyKernel source branch.
		run("git", "-C", anykernel, "fetch", "--depth", "1", "origin", ANYKERNEL_BRANCH)
		reference = "FETCH_HEAD"
		run(
			"git", "-C", anykernel, "restore", "--source=" + reference, "--worktree", "--", *missing
		)
	fstab = anykernel / "vendor_boot/vendor_ramdisk/first_stage_ramdisk/fstab.qcom"
	if not fstab.is_file() or not fstab.stat().st_size:
		raise RuntimeError("Missing AnyKernel device fstab: " + str(fstab))

# Link kernel outputs into the layout used by the packager.
def prepare_native_artifacts(output, modules, bazel=False):
	artifacts = output / "artifacts"
	artifacts.mkdir(exist_ok=True)
	sources = {name: output / name for name in ("vmlinux", ".config")}
	if bazel:
		sources["kernel.release"] = output / "include/config/kernel.release"
	else:
		sources.update({name: output / name for name in ("Module.symvers", "certs", "scripts")})
	boot = output if bazel else output / "arch/arm64/boot"
	for name in BOOT_ARTIFACTS:
		sources[name] = boot / name
		if not sources[name].is_file():
			raise FileNotFoundError(sources[name])
	if digest(sources["dtb"]) != digest(sources["dtb.img"]):
		raise RuntimeError("Native dtb and dtb.img differ")
	sources["tls.ko"] = modules["tls.ko"]
	if "rust_binder.ko" in modules:
		sources["rust_binder.ko"] = modules["rust_binder.ko"]
	elif (artifacts / "rust_binder.ko").is_symlink():
		(artifacts / "rust_binder.ko").unlink()
	for name, source in sources.items():
		destination = artifacts / name
		if destination.is_symlink() or destination.is_file():
			destination.unlink()
		elif destination.exists():
			raise RuntimeError("Unexpected artifact directory: " + str(destination))
		destination.symlink_to(source.resolve())
	return artifacts

# Check that the kernel image, modules and recorded toolchain agree.
def verify_kernel(artifacts, bazel=False):
	configuration = (artifacts / ".config").read_text()
	toolchain = dict(
		line.split("=", 1)
		for line in configuration.splitlines()
		if line.startswith(("CONFIG_CC_VERSION_TEXT=", "CONFIG_RUSTC_VERSION_TEXT="))
	)
	clang_version = (
		toolchain["CONFIG_CC_VERSION_TEXT"].strip('"') if bazel
		else capture(os.environ.get("CC", "clang"), "--version").splitlines()[0]
	)
	rust_version = None
	if rust_enabled(artifacts / ".config"):
		rust_version = (
			toolchain["CONFIG_RUSTC_VERSION_TEXT"].strip('"') if bazel
			else capture("rustc", "--version")
		)
	if 'CONFIG_CC_VERSION_TEXT="' + clang_version + '"' not in configuration:
		raise RuntimeError("Kernel was not built with the selected Clang")
	if rust_version and 'CONFIG_RUSTC_VERSION_TEXT="' + rust_version + '"' not in configuration:
		raise RuntimeError("Kernel was not built with the selected Rust")
	version = capture("make", "-s", "-C", KERNEL_ROOT, "kernelversion")
	release = capture("modinfo", "-F", "vermagic", artifacts / "tls.ko").split()[0]
	expected_release = (
		(artifacts / "kernel.release").read_text().strip() if bazel else version + "-Nezuko"
	)
	if (
		release != expected_release
		or not release.startswith(version + "-")
		or not release.endswith("-Nezuko")
	):
		raise RuntimeError("Unexpected kernel release " + release)
	comments = capture("llvm-readelf", "--string-dump=.comment", artifacts / "vmlinux")
	if clang_version not in comments or (
		rust_version and rust_version.replace("rustc ", "rustc version ", 1) not in comments
	):
		raise RuntimeError("vmlinux compiler provenance differs from the selected toolchain")
	image = (artifacts / "Image").read_bytes()
	if (
		"Linux version " + release + " "
	).encode() not in image or clang_version.encode() not in image:
		raise RuntimeError("Image release or compiler differs from the verified kernel")
	print("Verified", release, clang_version, rust_version or "Rust disabled")
	return clang_version, rust_version

# Sign and verify modules when kernel module signing is enabled.
def sign_modules(artifacts, trees, output):
	if "CONFIG_MODULE_SIG=y" not in (artifacts / ".config").read_text().splitlines():
		print("Module signing disabled by the kernel configuration")
		return
	certificate = artifacts / "certs/signing_key.x509"
	if (
		not certificate.stat().st_size
		or certificate.read_bytes() not in (artifacts / "vmlinux").read_bytes()
	):
		raise RuntimeError("The signing certificate does not belong to this vmlinux")
	public_certificate = output / "kernel-signing-cert.pem"
	run("openssl", "x509", "-inform", "DER", "-in", certificate, "-out", public_certificate)
	rebuilt = set(json.loads((output / "replaced-files.json").read_text()))
	marker = MODULE_SIGNATURE_MARKER
	for module in sorted(trees.glob("*/lib/modules/*.ko")):
		data = module.read_bytes()
		if not data.endswith(marker):
			if str(module.relative_to(trees)) not in rebuilt:
				raise RuntimeError(
					"Module is absent from the native staging manifest: " + module.name
				)
			run("llvm-strip", "--strip-debug", module)
			payload = module.read_bytes()
		else:
			end = len(data) - len(marker)
			signature_size = struct.unpack_from(">I", data, end - 4)[0]
			if data[end - 9 : end - 7] != b"\0\0":
				raise RuntimeError("Unsupported module signature header")
			payload = data[: end - 12 - signature_size]
		module.write_bytes(payload)
		run(
			artifacts / "scripts/sign-file", "sha1",
			artifacts / "certs/signing_key.pem", certificate,
			module,
		)
		signed = module.read_bytes()
		end = len(signed) - len(marker)
		signature_size = struct.unpack_from(">I", signed, end - 4)[0]
		if signed[: end - 12 - signature_size] != payload:
			raise RuntimeError("Signing changed the module payload")
		with tempfile.TemporaryDirectory() as directory:
			temporary = Path(directory)
			(temporary / "payload").write_bytes(payload)
			(temporary / "signature").write_bytes(signed[end - 12 - signature_size : end - 12])
			run(
				"openssl", "cms",
				"-verify", "-binary",
				"-inform", "DER",
				"-in", temporary / "signature",
				"-content", temporary / "payload",
				"-noverify",
				"-certfile", public_certificate,
				"-out", "/dev/null",
				stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
			)

# Check module symbol CRCs, partition placement and load metadata.
def verify_module_abi(build_output, trees, output, layout):
	providers = {}
	# A joint kernel and module build records everything in Module.symvers.
	for line in (build_output / "Module.symvers").read_text().splitlines():
		crc, name, provider, *_ = line.split()
		if provider == "vmlinux":
			providers[name] = int(crc, 16)
	modules = sorted(trees.glob("*/lib/modules/*.ko"))
	metadata = {path: elf_symbols(path) for path in modules}
	for path, (_, exports) in metadata.items():
		for name, (crc, _, _) in exports.items():
			if name in providers and providers[name] != crc:
				raise RuntimeError("Conflicting staged export " + name + " in " + str(path))
			providers[name] = crc
	failures = {}
	for path, (imports, _) in metadata.items():
		mismatches = {
			name: {"required": crc, "available": providers.get(name)}
			for name, crc in imports.items()
			if providers.get(name) != crc
		}
		if mismatches:
			failures[str(path.relative_to(trees))] = mismatches
	expected = native_inventory(layout)
	for part in expected:
		actual = {path.name for path in (trees / part / "lib/modules").glob("*.ko")}
		if actual != expected[part]:
			raise RuntimeError("Module inventory differs from device profile in " + part)
	placements = {}
	for part in expected:
		original = layout / part
		staged = trees / part / "lib/modules"
		for path in list(original.glob("modules.load*")) + [
			original / "modules.order",
			original / "modules.blocklist",
			original / "modules.softdep",
		]:
			if (
				path.is_file()
				and native_metadata(part, path.name, path.read_bytes())
				!= (staged / path.name).read_bytes()
			):
				raise RuntimeError("Device load metadata changed: " + part + "/" + path.name)
		for name in sorted(expected[part]):
			placements.setdefault(name, []).append(part + "/lib/modules/" + name)
		for line in (staged / "modules.dep").read_text().splitlines():
			for dependency in line.partition(":")[2].split():
				target = module_partition(dependency, part)
				provider = trees / target / "lib/modules" / Path(dependency).name
				if not provider.is_file():
					raise RuntimeError("Missing dependency path in " + part + ": " + dependency)
	write_json(output / "module-placement.json", placements)
	report = {
		"partition_copies": len(modules),
		"unique_modules": len({path.name for path in modules}),
		"abi_failures": failures,
	}
	write_json(output / "module-abi.json", report)
	if failures:
		raise RuntimeError("Staged module ABI check failed; see " + str(output / "module-abi.json"))
	print(
		"Verified module names and symbol CRCs:",
		report["unique_modules"],
		"unique,",
		len(modules),
		"copies",
	)

# Estimate the space and inodes needed for a new ext4 image.
def ext4_allocation(tree):
	paths = list(tree.rglob("*"))
	inodes = len(paths) + 128
	payload = sum(
		(path.lstat().st_size + 4095) // 4096 * 4096
		for path in paths
		if path.is_file() and not path.is_symlink()
	)
	overhead = max(16 * 1024 * 1024, payload // 20) + inodes * 4096
	return (payload + overhead + 4095) // 4096 * 4096, inodes

# Check that each image fits its device partition.
def verify_partition_capacities(output):
	for part, capacity in PARTITION_CAPACITIES.items():
		size = (output / (part + ".img")).stat().st_size
		if size > capacity:
			raise RuntimeError(
				f"{part} image is {size} bytes; OOS partition capacity is {capacity} bytes"
			)
		print(f"Verified {part} capacity: {size}/{capacity} bytes", flush=True)

# Build vendor_boot from the compiled DTB and staged ramdisk.
def build_vendor_boot(tools, trees, output, artifacts):
	ramdisk = output / "ramdisk"
	if ramdisk.exists():
		shutil.rmtree(ramdisk)
	shutil.copytree(trees / "vendor_boot", ramdisk, symlinks=True)
	raw = output / "ramdisk.cpio"
	with raw.open("wb") as stream:
		run(tools["mkbootfs"], ramdisk, stdout=stream)
	compressed = output / "vendor-ramdisk.lz4"
	run(tools["lz4"], "-l", "-12", "-f", raw, compressed)
	bootconfig = output / "vendor-bootconfig"
	bootconfig.write_text("\n".join(VENDOR_BOOTCONFIG) + "\n")
	# Use the original OOS v4 header parameters.
	run(
		tools["mkbootimg"],
		"--header_version", VENDOR_BOOT_HEADER_VERSION,
		"--pagesize", VENDOR_BOOT_PAGE_SIZE,
		"--base", VENDOR_BOOT_BASE,
		"--kernel_offset", VENDOR_BOOT_KERNEL_OFFSET,
		"--ramdisk_offset", VENDOR_BOOT_RAMDISK_OFFSET,
		"--tags_offset", VENDOR_BOOT_TAGS_OFFSET,
		"--dtb_offset", VENDOR_BOOT_DTB_OFFSET,
		"--vendor_cmdline", VENDOR_BOOT_CMDLINE,
		"--vendor_bootconfig", bootconfig,
		"--dtb", artifacts / "dtb",
		"--vendor_ramdisk", compressed,
		"--vendor_boot", output / "vendor_boot.img",
	)

# Create DLKM and vendor_boot images and copy the compiled DTBO.
def build_images(tools, trees, output, artifacts):
	vendor = output / "vendor_dlkm.img"
	size, inodes = ext4_allocation(trees / "vendor_dlkm")
	with vendor.open("wb") as stream:
		stream.truncate(size)
	contexts = output / "file_contexts"
	contexts.write_text("/vendor_dlkm(/.*)? u:object_r:vendor_file:s0\n")
	run(
		tools["mke2fs"],
		"-t", "ext4",
		"-b", "4096",
		"-I", "256",
		"-N", inodes,
		"-m", "0",
		"-L", "vendor_dlkm",
		"-O", "^has_journal",
		"-F", vendor,
		size // 4096,
	)
	run(
		tools["e2fsdroid"], "-e",
		"-s",
		"-T", FILESYSTEM_TIMESTAMP,
		"-S", contexts,
		"-a", "/vendor_dlkm",
		"-f", trees / "vendor_dlkm",
		vendor,
	)
	run(tools["e2fsck"], "-fn", vendor)
	run(tools["resize2fs"], "-M", vendor)
	run(tools["e2fsck"], "-fn", vendor)
	contexts.write_text("/system_dlkm(/.*)? u:object_r:system_dlkm_file:s0\n")
	run(
		tools["mkfs.erofs"],
		"-zlz4hc", "-T" + FILESYSTEM_TIMESTAMP,
		"--force-uid=0", "--force-gid=0",
		"--mount-point=/system_dlkm", "--file-contexts=" + str(contexts),
		output / "system_dlkm.img", trees / "system_dlkm",
	)
	run(tools["fsck.erofs"], output / "system_dlkm.img")
	build_vendor_boot(tools, trees, output, artifacts)
	shutil.copyfile(artifacts / "dtbo.img", output / "dtbo.img")
	verify_partition_capacities(output)

# Check the vendor_boot header, ramdisk table and bootconfig.
def verify_native_vendor_boot(image, output):
	with image.open("rb") as stream:
		header = stream.read(VENDOR_BOOT_HEADER_SIZE)
		magic, version, page, kernel, ramdisk, ramdisk_size = struct.unpack_from("<8s5I", header)
		tags, board, header_size, dtb_size, dtb = struct.unpack_from("<I16sIIQ", header, 2076)
		table_size, entries, entry_size, bootconfig_size = struct.unpack_from("<4I", header, 2112)
		if (magic, version, page, kernel, ramdisk, tags, board, header_size, dtb) != (
			b"VNDRBOOT",
			VENDOR_BOOT_HEADER_VERSION,
			VENDOR_BOOT_PAGE_SIZE,
			VENDOR_BOOT_BASE + VENDOR_BOOT_KERNEL_OFFSET,
			VENDOR_BOOT_BASE + VENDOR_BOOT_RAMDISK_OFFSET,
			VENDOR_BOOT_BASE + VENDOR_BOOT_TAGS_OFFSET,
			b"\0" * 16,
			VENDOR_BOOT_HEADER_SIZE,
			VENDOR_BOOT_BASE + VENDOR_BOOT_DTB_OFFSET,
		):
			raise RuntimeError("Unexpected native vendor_boot header")
		cmdline = VENDOR_BOOT_CMDLINE.encode()
		if header[28:2076].split(b"\0", 1)[0] != cmdline:
			raise RuntimeError("Packed command line differs from the recorded OOS image parameters")
		if (table_size, entries, entry_size) != (
			VENDOR_RAMDISK_ENTRY_SIZE,
			1,
			VENDOR_RAMDISK_ENTRY_SIZE,
		):
			raise RuntimeError("Expected one native platform ramdisk")

		# Round a byte count up to the next boot image page.
		def aligned(size):
			return (size + page - 1) // page * page

		table_offset = aligned(header_size) + aligned(ramdisk_size) + aligned(dtb_size)
		stream.seek(table_offset)
		size, offset, kind, name, *board_id = struct.unpack("<3I32s16I", stream.read(entry_size))
		if (size, offset, kind, name, board_id) != (ramdisk_size, 0, 1, b"\0" * 32, [0] * 16):
			raise RuntimeError("Unexpected native vendor ramdisk table")
		stream.seek(table_offset + aligned(table_size))
		if stream.read(bootconfig_size) != (output / "vendor-bootconfig").read_bytes():
			raise RuntimeError("Packed bootconfig differs from the generated native configuration")

# Extract the images and compare their payloads with the staged files.
def verify_images(tools, trees, output, artifacts):
	verify_native_vendor_boot(output / "vendor_boot.img", output)
	report = {}
	with tempfile.TemporaryDirectory(prefix="image-check-", dir=output) as directory:
		check = Path(directory)
		vendor = check / "vendor"
		vendor.mkdir()
		dumped = run(
			tools["debugfs"],
			"-R", "rdump / " + str(vendor),
			output / "vendor_dlkm.img", stdout=subprocess.DEVNULL,
			stderr=subprocess.PIPE, text=True,
		)
		for line in dumped.stderr.splitlines():
			if "Operation not permitted while changing ownership" not in line:
				print(line, flush=True)
		system = check / "system"
		run(
			tools["fsck.erofs"],
			"--no-preserve", "--extract=" + str(system),
			output / "system_dlkm.img", stdout=subprocess.DEVNULL,
		)
		boot = check / "boot"
		run(
			tools["unpack_bootimg"],
			"--boot_img", output / "vendor_boot.img",
			"--out", boot,
			stdout=subprocess.DEVNULL,
		)
		if (boot / "bootconfig").read_bytes() != (output / "vendor-bootconfig").read_bytes():
			raise RuntimeError("Packed bootconfig differs from the generated native configuration")
		if digest(boot / "dtb") != digest(artifacts / "dtb"):
			raise RuntimeError("Packed vendor_boot DTB differs from the native build")
		if digest(output / "dtbo.img") != digest(artifacts / "dtbo.img"):
			raise RuntimeError("Packed DTBO differs from the native build")
		report["device_trees"] = {
			"dtb_sha256": digest(boot / "dtb"),
			"dtbo_sha256": digest(output / "dtbo.img"),
		}
		raw = check / "ramdisk.cpio"
		with raw.open("wb") as stream:
			run(tools["lz4"], "-d", "-c", boot / "vendor_ramdisk00", stdout=stream)
		ramdisk = check / "ramdisk"
		ramdisk.mkdir()
		with raw.open("rb") as stream:
			run(
				tools["cpio"], "-idmu",
				"--quiet", "--no-preserve-owner",
				"--no-absolute-filenames", cwd=ramdisk,
				stdin=stream, stdout=subprocess.DEVNULL,
			)
		for part, extracted in (
			("vendor_dlkm", vendor),
			("system_dlkm", system),
			("vendor_boot", ramdisk),
		):
			expected = trees / part
			wanted = {
				str(path.relative_to(expected)) for path in expected.rglob("*") if path.is_file()
			}
			actual = {
				str(path.relative_to(extracted))
				for path in extracted.rglob("*")
				if path.is_file() and "lost+found" not in path.relative_to(extracted).parts
			}
			if actual != wanted:
				raise RuntimeError("Image file inventory differs in " + part)
			for name in wanted:
				if digest(expected / name) != digest(extracted / name):
					raise RuntimeError("Image file payload changed: " + part + "/" + name)
			modules = extracted / "lib/modules"
			report[part] = {
				"modules": len(list(modules.glob("*.ko"))),
				"verified_files": sum(path.is_file() for path in modules.iterdir()),
			}

	write_json(output / "image-payload.json", report)
	print("Verified image payloads:", report, flush=True)

# Create and sign the AnyKernel ZIP, then verify its contents and checksums.
def package_anykernel(anykernel, output, artifacts, keys, compiler, rust_version):
	names = PACKAGE_FILES
	shutil.copyfile(artifacts / "Image", anykernel / "Image")
	for name in names[1:]:
		shutil.copyfile(output / name, anykernel / name)
	installer_path = anykernel / "anykernel.sh"
	installer = (
		"\n".join(
			"kernel.compiler=" + compiler if line.startswith("kernel.compiler=") else line
			for line in installer_path.read_text().splitlines()
		)
		+ "\n"
	)
	if "flash_generic dtbo;" not in {line.strip() for line in installer.splitlines()}:
		installer += "\n# Canoe native device tree overlay\nflash_generic dtbo;\n"
	installer_path.write_text(installer)
	for part in ("vendor_boot", "vendor_dlkm", "system_dlkm", "dtbo"):
		if "flash_generic " + part not in installer:
			raise RuntimeError("AnyKernel installer does not flash " + part)
	selection = json.loads((output / "replaced-files.json").read_text())
	manifest = {
		"image_sha256": digest(artifacts / "Image"),
		"partition_sha256": {name: digest(output / name) for name in names[1:]},
		"dtb_sha256": digest(artifacts / "dtb"),
		"dtbo_sha256": digest(artifacts / "dtbo.img"),
		"release": capture("modinfo", "-F", "vermagic", artifacts / "tls.ko").split()[0],
		"clang": compiler,
		"rust": rust_version,
		"replacements": selection,
		"replacement_sha256": {name: digest(output / "trees" / name) for name in selection},
		"gki_rebuilt": sorted(
			{"tls.ko"} | {Path(name).name for name in selection if name.startswith("system_dlkm/")}
		),
		"gki_signatures": (
			"kernel signing certificate verified"
			if "CONFIG_MODULE_SIG=y" in (artifacts / ".config").read_text().splitlines()
			else "disabled by kernel configuration"
		),
	}
	manifest_text = json.dumps(manifest, indent=2) + "\n"
	(output / "module-set.json").write_text(manifest_text)
	identifier = hashlib.sha256(manifest_text.encode()).hexdigest()[:8]
	archive = anykernel / ("Nezuko-Macan-modules-" + identifier + "-signed.zip")
	tracked = capture("git", "-C", anykernel, "ls-files").splitlines()
	with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zipped:
		for name in dict.fromkeys(tracked + list(names)):
			path = anykernel / name
			# Leave the DTB inside vendor_boot so AK3 does not flash it separately.
			if (
				name not in PACKAGE_EXCLUDES
				and Path(name).parts[0] not in TEMPLATE_PARTITIONS
				and path.is_file()
			):
				zipped.write(path, name)
	environment = os.environ.copy()
	environment["NEZUKO_ZIP_PASS"] = (keys / ".store_pass").read_text().strip()
	run(
		"jarsigner",
		"-keystore", keys / "keystore.p12",
		"-storepass:env", "NEZUKO_ZIP_PASS",
		"-keypass:env", "NEZUKO_ZIP_PASS",
		"-sigalg", "SHA256withRSA",
		"-digestalg", "SHA-256",
		archive, (keys / ".alias").read_text().strip(),
		env=environment,
	)
	run("jarsigner", "-verify", archive)
	with zipfile.ZipFile(archive) as zipped:
		if zipped.testzip():
			raise RuntimeError("Archive integrity check failed")
		if any(Path(name).parts[0] in TEMPLATE_PARTITIONS for name in zipped.namelist()):
			raise RuntimeError("Archive contains unpacked module templates")
		for name in names:
			if hashlib.sha256(zipped.read(name)).hexdigest() != digest(anykernel / name):
				raise RuntimeError("Archive payload differs for " + name)
	(output / "SHA256SUMS").write_text(
		"".join(
			digest(anykernel / name) + "  " + os.path.relpath(anykernel / name, output) + "\n"
			for name in (*names, archive.name)
		)
	)
	archive.with_suffix(".zip.sha256").write_text(digest(archive) + "  " + archive.name + "\n")
	run("sha256sum", "-c", "SHA256SUMS", cwd=output)
	print(archive)

# Remove working module trees after the signed archive passes verification.
def cleanup_module_trees(anykernel, output):
	for part in TEMPLATE_PARTITIONS:
		path = anykernel / part
		if path.is_symlink():
			raise RuntimeError("Refusing to clean a symlinked template tree: " + str(path))
		if path.exists():
			shutil.rmtree(path)
	for path in (output / "trees", output / "ramdisk"):
		if path.exists():
			shutil.rmtree(path)
	print("Removed working module trees; source templates remain in AnyKernel Git")

# Read the build paths, signing keys and packaging options.
def parse_arguments():
	parser = argparse.ArgumentParser(description=__doc__)
	parser.add_argument("--build-output", type=Path, default=DEFAULT_BUILD_OUTPUT)
	parser.add_argument("--output", type=Path, default=DEFAULT_IMAGE_OUTPUT)
	parser.add_argument("--keys", type=Path, default=DEFAULT_KEYS)
	parser.add_argument("--module-layout", type=Path)
	parser.add_argument("--anykernel", type=Path)
	parser.add_argument("--bazel", action="store_true", help="Read artifacts from a Bazel distribution")
	parser.add_argument("--check-tools", action="store_true")
	parser.add_argument("--inventory-only", action="store_true")
	return parser.parse_args()

# Stage modules, build partition images and produce the signed archive.
def main():
	args = parse_arguments()
	tools = resolve_image_tools()
	if args.check_tools:
		for name, path in tools.items():
			print("Image tool", name + ":", path, flush=True)
		return
	for name in ("build_output", "output", "keys"):
		setattr(args, name, getattr(args, name).expanduser().resolve())
	args.anykernel = (args.anykernel or args.output.parent / "AnyKernel3").expanduser().resolve()
	args.module_layout = (args.module_layout or DEFAULT_MODULE_LAYOUT).expanduser().resolve()
	prepare_anykernel(args.anykernel)
	args.output.mkdir(parents=True, exist_ok=True)
	modules = native_modules(args.build_output)
	artifacts = prepare_native_artifacts(args.build_output, modules, bazel=args.bazel)
	compiler, rust_version = verify_kernel(artifacts, bazel=args.bazel)
	if args.inventory_only:
		stage_native_modules(
			args.build_output, args.output, args.module_layout, inventory_only=True
		)
		return
	stage_native_modules(
		args.build_output, args.output, args.module_layout, templates=args.anykernel
	)
	trees = args.output / "trees"
	sign_modules(artifacts, trees, args.output)
	verify_module_abi(args.build_output, trees, args.output, args.module_layout)
	build_images(tools, trees, args.output, artifacts)
	verify_images(tools, trees, args.output, artifacts)
	package_anykernel(args.anykernel, args.output, artifacts, args.keys, compiler, rust_version)
	cleanup_module_trees(args.anykernel, args.output)

if __name__ == "__main__":
	main()
