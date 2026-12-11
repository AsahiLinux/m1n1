#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
import sys, pathlib, traceback
sys.path.append(str(pathlib.Path(__file__).resolve().parents[1]))

import argparse, pathlib
from io import BytesIO

def volumespec(s):
    return tuple(s.split(":", 2))

parser = argparse.ArgumentParser(description='Run a Mach-O payload under the hypervisor')
parser.add_argument('-s', '--symbols', type=pathlib.Path)
parser.add_argument('-m', '--script', type=pathlib.Path, action='append', default=[])
parser.add_argument('-c', '--command', action="append", default=[])
parser.add_argument('-S', '--shell', action="store_true")
parser.add_argument('-e', '--hook-exceptions', action="store_true")
parser.add_argument('-d', '--debug-xnu', action="store_true")
parser.add_argument('-l', '--logfile', type=pathlib.Path)
parser.add_argument('-C', '--cpus', default=None)
parser.add_argument('--strip-node', action="append", default=[], metavar='SUBSTR',
                    help='Remove every ADT node whose name contains SUBSTR.')
parser.add_argument('-r', '--raw', action="store_true")
parser.add_argument('-E', '--entry-point', action="store", type=int, help="Entry point for the raw image", default=0x800)
parser.add_argument('-a', '--append-payload', type=pathlib.Path, action="append", default=[])
parser.add_argument('-i', '--append-initramfs', type=pathlib.Path, action="append", default=[])
parser.add_argument('--sptm-mode', choices=("none", "emulation", "nested"), default="none",
                    help='SPTM mode: none when no SPTM guest is used, emulation for SPRR/GXF emulation.')
parser.add_argument('--sprr-pool-size', type=int, default=2048, metavar='MiB',
                    help='pool reservation at the top of RAM for SPRR pagetables (default: 2048 MiB).')
parser.add_argument('-v', '--volume', type=volumespec, action='append',
                    help='Attach a 9P virtio device for file export to the guest. The argument is a host path to the '
                         'exported tree, joined by colon (\':\') with a tag under which the tree will be advertised '
                         'on the guest side.')
parser.add_argument('-p', '--sptm', type=pathlib.Path)
parser.add_argument('-t', '--txm', type=pathlib.Path)
parser.add_argument('--exclave-bundle', type=pathlib.Path,
                    help='Raw ExclaveCore bundle.')
parser.add_argument('--exclave-trustcache', type=pathlib.Path,
                    help='Raw ExclaveOS trust cache payload.')
parser.add_argument('--exclave-integrity-catalog', type=pathlib.Path,
                    help='Raw ExclaveOS integrity catalog payload.')
parser.add_argument('payload', type=pathlib.Path)
parser.add_argument('boot_args', default=[], nargs="*")
args = parser.parse_args()

if (args.sptm or args.txm) and not (args.sptm and args.txm):
    parser.error("--sptm and --txm must be used in conjunction")
if args.exclave_bundle and not args.sptm:
    parser.error("--exclave-bundle requires --sptm/--txm")
if any((args.exclave_bundle, args.exclave_trustcache, args.exclave_integrity_catalog)) and not all(
        (args.exclave_bundle, args.exclave_trustcache, args.exclave_integrity_catalog)):
    parser.error("--exclave-bundle, --exclave-trustcache and --exclave-integrity-catalog must be used together")
if args.sptm_mode == "none" and (args.sptm and args.txm):
    parser.error("--sptm/--txm must be used together with --sptm-mode other than none")
if args.sptm_mode != "none" and not (args.sptm and args.txm):
    parser.error("--sptm-mode other than none must be used together with --sptm/--txm")

from m1n1.proxy import *
from m1n1.proxyutils import *
from m1n1.utils import *
from m1n1.shell import run_shell
from m1n1.sysreg import *
from m1n1.hv import HV
from m1n1.hv.virtio import Virtio9PTransport
from m1n1.hw.pmu import PMU

iface = UartInterface()
p = M1N1Proxy(iface, debug=False)
bootstrap_port(iface, p)

def sptm_mode_arg(val):
    if val == "none":
        return SPTM_MODE.SPTM_NONE
    elif val == "emulation":
        return SPTM_MODE.SPTM_EMULATION
    elif val == "nested":
        return SPTM_MODE.SPTM_NESTED_VIRT
    raise ValueError()
args.sptm_mode = sptm_mode_arg(args.sptm_mode)

heap_mb = 128

initramfs_size = 0
if args.append_initramfs:
    for initramfs in args.append_initramfs:
        initramfs_size += initramfs.stat().st_size
    # reduced base heap size with known initramfs size
    heap_mb = 64 + 1 + (initramfs_size // (1024 * 1024))

u = ProxyUtils(p, heap_size = heap_mb * 1024 * 1024,
               m1n1_heap = 128 * 1024 * 1024)

# Setup counter redirect / AHCR_EL2 as expected by macOS for macho payloads
if not args.raw:
    chip_id = u.adt["/chosen"].chip_id
    if chip_id in (0x6030, 0x6031, 0x6032, 0x6034, 0x8122):
        u.msr(AGTCNTRDIR_EL1, 3)
        u.msr(AGTCNTRDIR_EL12, 3)

hv = HV(iface, p, u)

hv.hook_exceptions = args.hook_exceptions
hv.sptm_mode = args.sptm_mode
hv.sprr_pool_size = args.sprr_pool_size * 1024 * 1024

hv.init()

if args.cpus:
    avail = [i.name for i in hv.adt["/cpus"]]
    want = set(f"cpu{i}" for i in args.cpus)
    for cpu in avail:
        if cpu in want:
            continue
        try:
            del hv.adt[f"/cpus/{cpu}"]
            print(f"Disabled {cpu}")
        except KeyError:
            continue

if args.strip_node:
    def strip_nodes(node, path=""):
        for child in list(node):
            child_path = f"{path}/{child.name}"
            if any(pat.lower() in child.name.lower() for pat in args.strip_node):
                print(f"Removing ADT node {child_path}")
                del node[child.name]
            else:
                strip_nodes(child, child_path)

    strip_nodes(hv.adt)

if args.debug_xnu:
    hv.adt["chosen"].debug_enabled = 1

if args.volume:
    for path, tag in args.volume:
        hv.attach_virtio(Virtio9PTransport(root=path, tag=tag))

if args.logfile:
    hv.set_logfile(args.logfile.open("w"))

if len(args.boot_args) > 0:
    boot_args = " ".join(args.boot_args)
    hv.set_bootargs(boot_args)

symfile = None
if args.symbols:
    symfile = args.symbols.open("rb")

payload = args.payload.open("rb")

if args.append_payload:
    concat = BytesIO()
    concat.write(payload.read())
    for part in args.append_payload:
        concat.write(part.open("rb").read())
    concat.seek(0)
    payload = concat

if args.append_initramfs:
    concat = BytesIO()
    concat.write(payload.read())

    concat.write(b'm1n1_initramfs')
    concat.write(initramfs_size.to_bytes(4, byteorder='little'))

    for initramfs in args.append_initramfs:
        concat.write(initramfs.open("rb").read())
    concat.seek(0)
    payload = concat

if args.raw:
    hv.load_raw(payload.read(), entryoffset=args.entry_point)
elif args.sptm:
    hv.load_macos_sptm(args.payload, args.sptm, args.txm, symfile=symfile,
                      exclave_bundle_path=args.exclave_bundle,
                      exclave_trustcache_path=args.exclave_trustcache,
                      exclave_integrity_catalog_path=args.exclave_integrity_catalog)
else:
    hv.load_macho(payload, symfile=symfile)

PMU(u).reset_panic_counter()

for i in args.script:
    try:
        hv.run_script(i)
    except:
        traceback.print_exc()
        args.shell = True

for i in args.command:
    try:
        hv.run_code(i)
    except:
        traceback.print_exc()
        args.shell = True

if args.shell:
    run_shell(hv.shell_locals, "Entering hypervisor shell. Type ^D to start the guest.")

hv.start()

run_shell(hv.shell_locals, "Hypervisor exited. Entering shell.")

p.smp_stop_secondaries(True)
p.sleep(True)
