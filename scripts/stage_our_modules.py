#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Author: Madara273 <ravenhoxs@gmail.com>
"""Stage native kernel modules using the device partition inventories."""

import argparse
import json
import shutil
from pathlib import Path

from build_utils import capture, run, write_json

DEFAULT_MODULE_LAYOUT = Path(__file__).resolve().parent / "modules"

MODULE_PREFIXES = {
	"vendor_boot": "/lib/modules/",
	"vendor_dlkm": "/vendor/lib/modules/",
	"system_dlkm": "/system/lib/modules/",
}
PARTITIONS = {
	"system_dlkm": "system_dlkm",
	"vendor_dlkm": "vendor_dlkm",
	"vendor_boot": "vendor_boot/vendor_ramdisk",
}
DEPENDENCY_PARTITIONS = (
	("/system/", "system_dlkm"),
	("/system_dlkm/", "system_dlkm"),
	("/vendor/", "vendor_dlkm"),
	("/vendor_dlkm/", "vendor_dlkm"),
	("/lib/", "vendor_boot"),
)

# Normalize module names for dependency matching.
def module_key(name):
	return Path(name).stem.replace("-", "_")

# Identify the partition named by a module dependency path.
def module_partition(path, default):
	for prefix, part in DEPENDENCY_PARTITIONS:
		if path.startswith(prefix):
			return part
	return default

# Read module aliases, dependencies and build identity with modinfo.
def module_metadata(path):
	fields = {"alias": []}
	for line in capture("modinfo", path).splitlines():
		name, _, value = line.partition(":")
		if name == "alias":
			fields["alias"].append(value.strip())
		elif name in ("vermagic", "intree", "depends"):
			fields[name] = value.strip()
	return fields

# Index compiled modules from modules.order by filename.
def native_modules(output):
	modules = {}
	for line in (output / "modules.order").read_text().splitlines():
		path = (output / line).with_suffix(".ko")
		if path.name in modules:
			raise RuntimeError("Duplicate native module name: " + path.name)
		if not path.is_file():
			raise FileNotFoundError(path)
		modules[path.name] = path
	return modules

# Read the device module lists and check for invalid or repeated names.
def native_inventory(layout):
	inventory = {}
	for part in PARTITIONS:
		path = layout / part / "modules.list"
		names = [
			line.strip()
			for line in path.read_text().splitlines()
			if line.strip() and not line.lstrip().startswith("#")
		]
		if (
			not names
			or len(names) != len(set(names))
			or any(Path(name).name != name or not name.endswith(".ko") for name in names)
		):
			raise ValueError("Invalid module inventory: " + str(path))
		inventory[part] = set(names)
	inventory["system_dlkm"].discard("zram.ko")
	inventory["system_dlkm"].add("zram_gki.ko")
	return inventory

# Apply the device rules for zram names, load lists and blocklists.
def native_metadata(part, name, data):
	if part != "system_dlkm":
		return data
	text = data.decode().replace("zram.ko", "zram_gki.ko")
	if name.startswith("modules.load"):
		text = "\n".join(line for line in text.splitlines() if line.strip() != "zram_gki.ko") + "\n"
	if name == "modules.blocklist":
		text = text.rstrip() + "\nblocklist zram_gki\n"
	return text.encode()

# Rebuild dependency paths across the ramdisk and DLKM partitions.
def update_dependencies(trees, metadata):
	prefixes = MODULE_PREFIXES
	partition_modules = {
		part: {module_key(path.name): path for path in (trees / part / "lib/modules").glob("*.ko")}
		for part in prefixes
	}
	first_stage = {
		module_key(line.split()[0])
		for path in (trees / "vendor_boot/lib/modules").glob("modules.load*")
		for line in path.read_text().splitlines()
		if line.strip() and not line.lstrip().startswith("#")
	}

	# Convert a module reference to the path used by its partition.
	def canonical(value, context):
		part = module_partition(value, context)
		name = Path(value).name
		if part == "system_dlkm" and name == "zram.ko":
			name = "zram_gki.ko"
		return prefixes[part] + name

	module_owners = {}
	for part, modules in partition_modules.items():
		for path in modules.values():
			module_owners[prefixes[part] + path.name] = part, path
	partition_orders, partition_references = {}, {}
	for part in prefixes:
		load_order, module_references = [], {}
		for line in (trees / part / "lib/modules/modules.dep").read_text().splitlines():
			if not line.strip() or line.lstrip().startswith("#"):
				continue
			left, separator, right = line.partition(":")
			if not separator:
				raise RuntimeError("Invalid module dependency row: " + line)
			key = canonical(left, part)
			if key not in module_owners:
				raise RuntimeError("Module metadata refers to an absent file: " + key)
			if key not in module_references:
				load_order.append(key)
			module_references[key] = [canonical(value, part) for value in right.split()]
		for path in partition_modules[part].values():
			key = prefixes[part] + path.name
			if key not in module_references:
				load_order.append(key)
				module_references[key] = []
		partition_orders[part], partition_references[part] = load_order, module_references
	declared_dependencies = {}
	for key, (part, path) in module_owners.items():
		declared_dependencies[key] = list(
			filter(None, metadata[path.name].get("depends", "").split(","))
		)
	for context in prefixes:
		load_order = partition_orders[context].copy()
		seen = set(load_order)
		lines = []
		for key in load_order:
			part, path = module_owners[key]
			original = partition_references[context].get(
				key, partition_references[part].get(key, [])
			)
			original = {module_key(value): value for value in original if value in module_owners}
			paths = []
			for dependency in declared_dependencies[key]:
				dependency = dependency.replace("-", "_")
				if dependency in original:
					target = original[dependency]
				elif dependency in partition_modules[part]:
					target = prefixes[part] + partition_modules[part][dependency].name
				elif dependency in partition_modules["system_dlkm"]:
					target = (
						prefixes["system_dlkm"] + partition_modules["system_dlkm"][dependency].name
					)
				elif part == "vendor_boot" and dependency in partition_modules["vendor_dlkm"]:
					if (
						module_key(path.name) not in first_stage
						and module_key(path.name) in partition_modules["vendor_dlkm"]
					):
						continue
					raise RuntimeError(
						"Late dependency for first-stage module " + key + ": " + dependency
					)
				elif part == "vendor_dlkm" and dependency in partition_modules["vendor_boot"]:
					# These dependencies are loaded from the first stage ramdisk.
					continue
				else:
					raise RuntimeError("Missing module dependency for " + key + ": " + dependency)
				paths.append(target)
				if target not in seen:
					load_order.append(target)
					seen.add(target)
			lines.append(key + ":" + (" " + " ".join(paths) if paths else ""))
		modules = trees / context / "lib/modules"
		(modules / "modules.dep").write_text("\n".join(lines) + "\n")
		for path in modules.glob("*.bin"):
			path.unlink()

# Copy compiled modules and prepare their device load metadata.
def stage_native_modules(build_output, output, layout, inventory_only=False, templates=None):
	for source in (build_output, layout):
		if output == source or source in output.parents or output in source.parents:
			raise RuntimeError("Module sources and generated output must be separate")
	sources = native_modules(build_output)
	inventory = native_inventory(layout)
	missing = {
		part: sorted(names - sources.keys())
		for part, names in inventory.items()
		if names - sources.keys()
	}
	write_json(
		output / "module-inventory.json",
		{
			"compiled": sorted(sources),
			"missing": missing,
			"partitions": {part: sorted(names) for part, names in inventory.items()},
		},
	)
	if missing:
		raise RuntimeError("Missing native modules: " + json.dumps(missing))
	module_names = set().union(*inventory.values())
	metadata = {name: module_metadata(sources[name]) for name in sorted(module_names | {"tls.ko"})}
	expected_version = metadata["tls.ko"].get("vermagic", "")
	for name in sorted(module_names):
		if metadata[name].get("vermagic", "") != expected_version:
			raise RuntimeError("Module kernel version differs: " + name)
		if metadata[name].get("intree", "") != "Y":
			raise RuntimeError("Module was not built in the kernel tree: " + name)
	if inventory_only:
		print("Native inventory verified:", len(sources), "compiled modules")
		return
	trees = output / "trees"
	if trees.exists():
		shutil.rmtree(trees)
	replaced = []
	for part in PARTITIONS:
		template = (templates or layout) / PARTITIONS[part]
		if (template / "lib/modules").is_dir():
			shutil.copytree(
				template,
				trees / part,
				symlinks=True,
				ignore=shutil.ignore_patterns("*.ko", "modules.*", ".gitkeep"),
			)
		modules = trees / part / "lib/modules"
		modules.mkdir(parents=True, exist_ok=True)
		for path in (layout / part).glob("modules.*"):
			if path.name not in ("modules.list", "modules.alias"):
				(modules / path.name).write_bytes(
					native_metadata(part, path.name, path.read_bytes())
				)
		if part == "system_dlkm" and not (modules / "modules.blocklist").exists():
			(modules / "modules.blocklist").write_text("blocklist zram_gki\n")
		aliases = ["# Aliases extracted from native modules."]
		for name in sorted(inventory[part]):
			destination = modules / name
			shutil.copyfile(sources[name], destination)
			# Preserve native BTF: it was generated against this build’s vmlinux.
			run("llvm-strip", "--strip-debug", destination)
			replaced.append(str(destination.relative_to(trees)))
			for alias in metadata[name]["alias"]:
				aliases.append("alias " + alias + " " + module_key(name))
		(modules / "modules.alias").write_text("\n".join(aliases) + "\n")
	update_dependencies(trees, metadata)
	write_json(output / "replaced-files.json", sorted(replaced))
	print("Staged", len(replaced), "native module copies")

# Read the module source, staging directory and device layout paths.
def parse_arguments():
	parser = argparse.ArgumentParser(description=__doc__)
	parser.add_argument("--build-output", required=True, type=Path)
	parser.add_argument("--output", required=True, type=Path)
	parser.add_argument("--module-layout", type=Path, default=DEFAULT_MODULE_LAYOUT)
	return parser.parse_args()

# Load staging options and prepare the compiled modules.
def main():
	args = parse_arguments()
	args.output.mkdir(parents=True, exist_ok=True)
	stage_native_modules(
		args.build_output.resolve(), args.output.resolve(), args.module_layout.resolve()
	)

if __name__ == "__main__":
	main()
