#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Author: Madara273 <ravenhoxs@gmail.com>
"""Shared process helpers for module staging and image packaging."""

import json
import subprocess

# Run a command and stop if it fails.
def run(*args, **kwargs):
	return subprocess.run([str(arg) for arg in args], check=True, **kwargs)

# Run a command and return its output without surrounding whitespace.
def capture(*args):
	return subprocess.check_output([str(arg) for arg in args], text=True).strip()

# Check whether Rust is enabled in the kernel configuration.
def rust_enabled(configuration):
	return "CONFIG_RUST=y" in configuration.read_text().splitlines()

# Write a JSON report with readable indentation.
def write_json(path, data):
	path.write_text(json.dumps(data, indent=2) + "\n")
