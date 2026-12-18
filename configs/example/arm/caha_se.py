# Copyright (c) 2026
# All rights reserved.

"""Dual-chiplet 32-core CA-HA CHI syscall-emulation workload runner."""

import argparse
import math
import os
import sys

import m5
from m5.objects import *

m5.util.addToPath("../..")

from common import ObjectList
from common.cores.arm import HPI, O3_ARM_v7a
from ruby import Ruby
from caha_routing_helper import (
    cache_chiplet_map_from_route_nodes,
    configure_system_route_helpers,
)


NUM_CPUS = 32
NUM_CA_HA_SLICES = 32
NUM_MEM_CHANNELS = 8
NOC_CONFIG_NAME = "ca_ha_4x12.py"


class CAHAO3CPU(O3_ARM_v7a.O3_ARM_v7a_3):
    """8-wide server-class ARM O3 CPU configuration."""

    fetchWidth = 8
    decodeWidth = 8
    renameWidth = 8
    commitWidth = 8
    squashWidth = 8

    dispatchWidth = 13
    issueWidth = 13
    wbWidth = 13

    numROBEntries = 224
    LQEntries = 76
    SQEntries = 58
    numIQEntries = 97
    numPhysIntRegs = 280
    numPhysFloatRegs = 256
    numPhysVecRegs = 256
    fetchBufferSize = 64


cpu_types = {
    "timing": TimingSimpleCPU,
    "minor": MinorCPU,
    "hpi": HPI.HPI,
    "o3": CAHAO3CPU,
}


def _set_cpu_heartbeat(cpus, heartbeat_insts):
    for cpu in cpus:
        cpu.heartbeat_insts = heartbeat_insts


def _parse_redirects(raw_redirects):
    redirects = []
    for raw in raw_redirects:
        if "=" not in raw:
            raise ValueError(f"redirect must be APP=HOST[:HOST...] form: {raw}")
        app_path, host_paths = raw.split("=", 1)
        hosts = [p for p in host_paths.split(":") if p]
        if not app_path or not hosts:
            raise ValueError(f"redirect must be APP=HOST[:HOST...] form: {raw}")
        redirects.append(RedirectPath(app_path=app_path, host_paths=hosts))
    return redirects


def _append_redirect_paths(system, redirects):
    for idx, redirect in enumerate(redirects):
        setattr(system, f"se_redirect{idx}", redirect)
    system.redirect_paths = list(system.redirect_paths) + redirects


def _configure_topology(args, parser):
    if args.heartbeat_insts < 0:
        parser.error("--heartbeat-insts must be a non-negative integer")
    if args.d2d_link_latency < 1:
        parser.error("--d2d-link-latency must be >= 1")
    if args.d2d_link_width < 1:
        parser.error("--d2d-link-width must be >= 1")

    args.num_cpus = NUM_CPUS
    args.num_l2caches = 1
    args.num_l3caches = NUM_CA_HA_SLICES
    args.num_dirs = NUM_MEM_CHANNELS
    args.mem_channels = NUM_MEM_CHANNELS
    args.topology = "CustomMesh"
    args.chi_config = os.path.join(
        os.path.dirname(__file__), "..", "noc_config", NOC_CONFIG_NAME
    )
    args.network = "garnet"
    args.ruby_clock = "2GHz"
    args.link_width_bits = 256
    args.enable_custom_route_table = True
    configure_system_route_helpers(args, args.chi_config)


def _configure_caha_controllers(system, args):
    block_size_bits = int(math.log(args.cacheline_size, 2))
    if (1 << block_size_bits) != args.cacheline_size:
        m5.fatal("--cacheline_size must be a power of 2")

    try:
        node_id_to_chiplet = cache_chiplet_map_from_route_nodes(system.ruby)
    except ValueError as exc:
        m5.fatal(str(exc))

    for cpu in system.cpu:
        cpu.l1d.l1d_amo_policy = 0
        cpu.l1d.hnf_amo_policy = 0
        cpu.l1d.cache_block_size_bits = block_size_bits
        if hasattr(cpu, "l2"):
            cpu.l2.hnf_amo_policy = 0
            cpu.l2.cache_block_size_bits = block_size_bits

    for ha in system.ruby.hnf:
        for cntrl in ha.getAllControllers():
            version = int(cntrl.version)
            if (
                version >= len(node_id_to_chiplet) or
                node_id_to_chiplet[version] < 0
            ):
                m5.fatal(
                    "custom route node metadata has no HA Cache version %d",
                    version,
                )
            cntrl.hnf_amo_policy = 0
            cntrl.cache_block_size_bits = block_size_bits
            cntrl.hnf_chiplet_id = node_id_to_chiplet[version]
            cntrl.node_id_to_chiplet = node_id_to_chiplet
            cntrl.ha_stash_policy = {"none": 0, "local": 1, "system": 2, "dynamic": 3}[args.ha_stash_policy]
            cntrl.ca_stash_policy = {"naive": 0, "invalid": 1, "cold": 2, "elastic": 3, "telum": 4}[args.ca_stash_policy]
            cntrl.ca_stash_cold_cycles = args.stash_cold_cycles

    for ca in getattr(system.ruby, "ca", []):
        for cntrl in ca.getAllControllers():
            cntrl.hnf_amo_policy = 0
            cntrl.cache_block_size_bits = block_size_bits
            cntrl.ha_stash_policy = {"none": 0, "local": 1, "system": 2, "dynamic": 3}[args.ha_stash_policy]
            cntrl.ca_stash_policy = {"naive": 0, "invalid": 1, "cold": 2, "elastic": 3, "telum": 4}[args.ca_stash_policy]
            cntrl.ca_stash_cold_cycles = args.stash_cold_cycles
            cntrl.cache.telum_stash = args.ca_stash_policy == "telum"

    print(
        "CA-HA 32-core SE: cpu=%s l1d=%s l2=%s ca_slice=%s "
        "d2d_lat=%d d2d_bw=%dB mem_frontend=%s mem_backend=%s stash=HA:%s/CA:%s"
        % (
            args.cpu,
            args.l1d_size,
            args.l2_size,
            args.l3_size,
            args.d2d_link_latency,
            args.d2d_link_width,
            args.mem_frontend_latency,
            args.mem_backend_latency,
            args.ha_stash_policy,
            args.ca_stash_policy,
        )
    )


def _create_process(args):
    process = Process(pid=100)
    process.executable = args.cmd
    process.cmd = args.arg if args.arg else [args.cmd]
    process.cwd = args.cwd
    process.gid = os.getgid()
    process.env = args.env
    process.output = os.path.join(m5.options.outdir, "stdout.txt")
    process.errout = os.path.join(m5.options.outdir, "stderr.txt")
    if args.input:
        process.input = args.input
    return process


def create(args):
    cpu_class = cpu_types[args.cpu]
    cpu_class.numThreads = 1

    if args.interp_dir:
        from m5.core import setInterpDir

        setInterpDir(args.interp_dir)
        args.interp_dir = None

    system = System(
        cpu=[cpu_class(cpu_id=i) for i in range(NUM_CPUS)],
        mem_mode=cpu_class.memory_mode(),
        mem_ranges=[AddrRange(start=0x200000000, size=args.mem_size)],
        cache_line_size=args.cacheline_size,
    )

    system.voltage_domain = VoltageDomain(voltage=args.sys_voltage)
    system.clk_domain = SrcClockDomain(
        clock=args.sys_clock, voltage_domain=system.voltage_domain
    )
    system.cpu_voltage_domain = VoltageDomain()
    system.cpu_clk_domain = SrcClockDomain(
        clock=args.cpu_freq, voltage_domain=system.cpu_voltage_domain
    )
    for cpu in system.cpu:
        cpu.clk_domain = system.cpu_clk_domain
        cpu.createInterruptController()

    _set_cpu_heartbeat(system.cpu, args.heartbeat_insts)

    process = _create_process(args)
    system.workload = SEWorkload.init_compatible(
        args.cmd,
        remote_gdb_port=0,
        wait_for_remote_gdb=False,
    )

    for cpu in system.cpu:
        cpu.workload = process
        cpu.createThreads()

    Ruby.create_system(args, False, system, cpus=system.cpu)
    for ctrl in getattr(system, "mem_ctrls", []):
        ctrl.static_frontend_latency = args.mem_frontend_latency
        ctrl.static_backend_latency = args.mem_backend_latency
    _append_redirect_paths(system, _parse_redirects(args.redirect))
    system.ruby.clk_domain = SrcClockDomain(
        clock=args.ruby_clock, voltage_domain=system.voltage_domain
    )

    for i, cpu in enumerate(system.cpu):
        system.ruby._cpu_ports[i].connectCpuPorts(cpu)

    _configure_caha_controllers(system, args)

    return system


def run(args):
    print("WORKLOAD BEGIN cmd=%s" % " ".join(args.arg if args.arg else [args.cmd]))
    sys.stdout.flush()

    m5.stats.reset()
    event = m5.simulate()
    m5.stats.dump()

    exit_msg = event.getCause()
    exit_code = event.getCode()
    if exit_msg == "exiting with last active thread context" and exit_code == 0:
        status = "exited"
    else:
        status = str(exit_code)

    print("%s @ tick %d (code=%d)" % (exit_msg, m5.curTick(), exit_code))
    print("WORKLOAD END status=%s" % status)
    sys.stdout.flush()
    sys.exit(exit_code)


def main():
    parser = argparse.ArgumentParser(
        description="32-core dual-chiplet CA-HA CHI SE workload runner"
    )
    parser.add_argument("--cmd", required=True, help="Path to workload ELF")
    parser.add_argument("--arg", action="append", default=[],
                        help="Workload argv token; pass once per argument")
    parser.add_argument("--input", type=str, default=None,
                        help="Path to host stdin file")
    parser.add_argument("--cwd", type=str, default=os.getcwd())
    parser.add_argument("--env", action="append", default=[],
                        help="Environment assignment; pass once per variable")
    parser.add_argument("--redirect", action="append", default=[],
                        help="Path redirect as APP=HOST[:HOST...]")
    parser.add_argument("--interp-dir", type=str, default=None,
                        help="Host parent directory prepended to ELF interpreter path")

    parser.add_argument("--cpu", choices=list(cpu_types.keys()), default="o3")
    parser.add_argument("--cpu-freq", type=str, default="3GHz")
    parser.add_argument("--sys-clock", type=str, default="1GHz")
    parser.add_argument("--sys-voltage", type=str, default="1.0V")
    parser.add_argument("--heartbeat-insts", type=int, default=0)

    parser.add_argument("--mem-type", default="DDR5_4400_4x8",
                        choices=ObjectList.mem_list.get_names())
    parser.add_argument("--mem-ranks", type=int, default=None)
    parser.add_argument("--mem-size", type=str, default="8GiB")
    parser.add_argument("--enable-dram-powerdown", action="store_true")
    parser.add_argument("--mem-channels-intlv", type=int, default=0)
    parser.add_argument("--mem-frontend-latency", default="26.5ns",
                        help="Static memory controller frontend latency (default: %(default)s)")
    parser.add_argument("--mem-backend-latency", default="26.5ns",
                        help="Static memory controller backend latency (default: %(default)s)")

    parser.add_argument("--l1d_size", type=str, default="64KiB")
    parser.add_argument("--l1i_size", type=str, default="64KiB")
    parser.add_argument("--l2_size", type=str, default="1MiB")
    parser.add_argument("--l3_size", type=str, default="1MiB")
    parser.add_argument("--l1d_assoc", type=int, default=4)
    parser.add_argument("--l1i_assoc", type=int, default=4)
    parser.add_argument("--l2_assoc", type=int, default=8)
    parser.add_argument("--l3_assoc", type=int, default=16)
    parser.add_argument("--ha-stash-policy", choices=("none", "local", "system", "dynamic"), default="none")
    parser.add_argument("--ca-stash-policy", choices=("naive", "invalid", "cold", "elastic", "telum"), default="elastic")
    parser.add_argument("--stash-cold-cycles", type=int, default=200000)
    parser.add_argument("--cacheline_size", type=int, default=64)

    parser.add_argument("--d2d-link-latency", type=int, default=40,
                        help="One-way D2D latency in Ruby cycles (default: 40, 20 ns at 2 GHz)")
    parser.add_argument("--d2d-link-width", type=int, default=64,
                        help="Cross-die D2D flit width in bytes (default: 64)")

    Ruby.define_options(parser)
    args = parser.parse_args()
    if args.ha_stash_policy == "dynamic" and args.ca_stash_policy != "telum":
        parser.error("dynamic HA Stash requires --ca-stash-policy telum")

    if not os.path.isfile(args.cmd):
        parser.error(f"--cmd not found: {args.cmd}")
    if not args.arg:
        args.arg = [args.cmd]
    if args.arg[0] != args.cmd:
        parser.error("first --arg must be the workload executable path")
    if args.input and not os.path.isfile(args.input):
        parser.error(f"--input not found: {args.input}")
    if args.interp_dir and not os.path.isdir(args.interp_dir):
        parser.error(f"--interp-dir not found: {args.interp_dir}")

    _configure_topology(args, parser)

    root = Root(full_system=False)
    root.system = create(args)

    m5.instantiate()
    run(args)


if __name__ == "__m5_main__":
    main()
