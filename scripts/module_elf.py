#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Author: Madara273 <ravenhoxs@gmail.com>
"""Read module ABI data."""

import struct

ELF64_LITTLE_ENDIAN = b"\x7fELF\x02\x01"
ELF_SECTION_FORMAT = "<IIQQQQIIQQ"
ELF_SYMBOL_FORMAT = "<IBBHQQ"
ELF_SYMBOL_TABLE = 2
LEGACY_VERSION_ENTRY_SIZE = 64

# Read module imports and exports with their symbol CRCs.
def elf_symbols(path):
	data = path.read_bytes()
	if data[:6] != ELF64_LITTLE_ENDIAN:
		raise RuntimeError("Expected a little-endian ELF64 module: " + str(path))
	section_offset = struct.unpack_from("<Q", data, 40)[0]
	entry_size, section_count, names_index = struct.unpack_from("<HHH", data, 58)
	sections = [
		struct.unpack_from(ELF_SECTION_FORMAT, data, section_offset + index * entry_size)
		for index in range(section_count)
	]
	names_header = sections[names_index]
	names_data = data[names_header[4] : names_header[4] + names_header[5]]
	section_names = [names_data[section[0] :].split(b"\0", 1)[0].decode() for section in sections]
	contents = {
		name: data[section[4] : section[4] + section[5]]
		for name, section in zip(section_names, sections)
	}
	symbols = {}
	for section in sections:
		if section[1] != ELF_SYMBOL_TABLE:
			continue
		table = sections[section[6]]
		strings = data[table[4] : table[4] + table[5]]
		for entry in range(section[4], section[4] + section[5], section[9]):
			name, _, _, index, value, length = struct.unpack_from(ELF_SYMBOL_FORMAT, data, entry)
			symbols[strings[name:].split(b"\0", 1)[0].decode()] = index, value, length

	# Read a symbol's data from its ELF section.
	def value_at(symbol):
		index, value, _ = symbols[symbol]
		section = sections[index]
		return data[section[4] + value - section[3] : section[4] + section[5]]

	exported_symbols = {}
	for symbol in symbols:
		if symbol.startswith("__crc_"):
			name = symbol[6:]
			crc = struct.unpack_from("<I", value_at(symbol))[0]
			owner = section_names[symbols["__ksymtab_" + name][0]]
			kind = "EXPORT_SYMBOL_GPL" if "gpl" in owner else "EXPORT_SYMBOL"
			namespace = value_at("__kstrtabns_" + name).split(b"\0", 1)[0].decode()
			exported_symbols[name] = crc, kind, namespace
	imported_versions = {}
	if "__version_ext_names" in contents:
		names = contents["__version_ext_names"].rstrip(b"\0").split(b"\0")
		for index, name in enumerate(names):
			imported_versions[name.decode()] = struct.unpack_from(
				"<I", contents["__version_ext_crcs"], index * 4
			)[0]
	else:
		table = contents.get("__versions", b"")
		for index in range(0, len(table), LEGACY_VERSION_ENTRY_SIZE):
			name = table[index + 8 : index + LEGACY_VERSION_ENTRY_SIZE].split(b"\0", 1)[0].decode()
			imported_versions[name] = struct.unpack_from("<Q", table, index)[0]
	return imported_versions, exported_symbols
