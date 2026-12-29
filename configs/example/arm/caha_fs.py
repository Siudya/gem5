# Copyright (c) 2024 The Regents of the University of California
# All rights reserved.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions are
# met: redistributions of source code must retain the above copyright
# notice, this list of conditions and the following disclaimer;
# redistributions in binary form must reproduce the above copyright
# notice, this list of conditions and the following disclaimer in the
# documentation and/or other materials provided with the distribution;
# neither the name of the copyright holders nor the names of its
# contributors may be used to endorse or promote products derived from
# this software without specific prior written permission.
#
# THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
# "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
# LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
# A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
# OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
# SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
# LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
# DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
# THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
# (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
# OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

"""
Dual-chiplet 32-core CA-HA full-system ARM simulation script.

Topology: locked to 2-die 32-core 4x12 CustomMesh (ca_ha_4x12.py) with
chiplet-local Caching Agents (CA), cacheless global Home Agents (HA), and
4 bidirectional Die-to-Die (D2D) links.

Modes of operation:
  Linux FS:     gem5.opt caha_fs.py --kernel <vmlinux> --initrd <cpio.gz> --cpu <timing|minor|hpi|o3>
  Restore:      gem5.opt caha_fs.py --kernel <vmlinux> --initrd <cpio.gz> --restore <cpt_dir> --cpu o3
  Bare-metal:   gem5.opt caha_fs.py --bare-metal <elf> --cpu timing
"""

import argparse
import math
import os
import sys

import m5
import _m5.core
from m5.objects import *
from m5.options import *
from m5.util import addToPath
from m5.util.convert import toMemorySize

m5.util.addToPath("../..")

import devices
try:
    from m5.objects.KvmGic import MuxingKvmGicV3
except ImportError:
    MuxingKvmGicV3 = None

from common import (
    ObjectList,
    SysPaths,
)
from common.cores.arm import (
    HPI,
    O3_ARM_v7a,
)
from ruby import Ruby
from caha_routing_helper import (
    cache_chiplet_map_from_route_nodes,
    configure_system_route_helpers,
)


NUM_CPUS = 32
NUM_CA_HA_SLICES = 32
NUM_MEM_CHANNELS = 8
NOC_CONFIG_NAME = "ca_ha_4x12.py"
HA_STASH_POLICIES = {
    "none": 0, "local": 1, "system": 2, "dynamic": 3,
    "sdm-aa": 4, "sdm-ab": 5, "sdm-ba": 6, "hybrid": 7,
    "latency-only": 8, "sdm-only": 9, "hybrid-v2": 10,
    "dsr-gate": 11, "ascc-gate": 12, "local-dsr": 13, "local-ssl": 14,
}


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


def _get_target_cpus(system):
    return [
        cpu
        for cluster in system.cpu_cluster
        for cpu in cluster.cpus
    ]


def _get_boot_cpus(system):
    return getattr(system, "boot_cpus", _get_target_cpus(system))


def _using_pdes(root):
    for obj in root.descendants():
        if (
            not m5.proxy.isproxy(obj.eventq_index)
            and obj.eventq_index != root.eventq_index
        ):
            return True
    return False


def _set_cpu_heartbeat(system, heartbeat_insts):
    cpus = list(_get_target_cpus(system))
    for cpu in getattr(system, "boot_cpus", []):
        if cpu not in cpus:
            cpus.append(cpu)
    for cpu in cpus:
        cpu.heartbeat_insts = heartbeat_insts


def _get_switch_boot_cpu_class():
    if "ArmV8KvmCPU" not in ObjectList.cpu_list.get_names():
        m5.fatal("ArmV8KvmCPU is not available in this gem5 build")
    return ObjectList.cpu_list.get("ArmV8KvmCPU")


def _is_kvm_cpu(cpu_class):
    return ObjectList.is_kvm_cpu(cpu_class)


def _make_platform(use_kvm):
    platform = VExpress_GEM5_V2()

    if not use_kvm:
        return platform

    if MuxingKvmGicV3 is None:
        m5.fatal("MuxingKvmGicV3 is not available in this gem5 build")

    platform.gic = MuxingKvmGicV3(
        dist_addr=0x2C000000,
        redist_addr=0x2C010000,
        it_lines=512,
        maint_int=ArmPPI(num=25),
        its=Gicv3Its(pio_addr=0x2E010000),
    )
    platform.gic.cpu_max = 128

    return platform


def _configure_kvm(system, cpus, target_cpus):
    system.kvm_vm = KvmVM()
    system.release = ArmDefaultRelease.for_kvm()
    system._have_psci = True
    system.kvm_affinity_fold_16 = True

    for idx, cpu in enumerate(cpus):
        cpu.usePerf = False
        cpu.socket_id = int(cpu.cpu_id) // 16
        for obj in cpu.descendants():
            obj.eventq_index = 0
        cpu.eventq_index = idx + 1

    for cpu in target_cpus:
        cpu.socket_id = int(cpu.cpu_id) // 16


def _configure_cpu_affinity(system, cpus):
    system.kvm_affinity_fold_16 = True
    for cpu in cpus:
        cpu.socket_id = int(cpu.cpu_id) // 16


def _configure_kvm_quantum(root):
    if _using_pdes(root):
        sim_quantum = "1ms"
        m5.util.inform(
            "Running in PDES mode with a %s simulation quantum.",
            sim_quantum,
        )
        root.sim_quantum = int(1e9)


def _make_boot_cpus(system, boot_cpu_class, target_cpus, heartbeat_insts):
    boot_cpus = []
    for target_cpu in target_cpus:
        boot_cpu = boot_cpu_class(
            cpu_id=target_cpu.cpu_id,
            clk_domain=target_cpu.clk_domain,
        )
        boot_cpu.socket_id = target_cpu.socket_id
        boot_cpu.workload = target_cpu.workload
        boot_cpu.isa = target_cpu.isa
        boot_cpu.progress_interval = target_cpu.progress_interval
        boot_cpu.heartbeat_insts = heartbeat_insts
        boot_cpu.createThreads()
        boot_cpu.createInterruptController()
        boot_cpus.append(boot_cpu)
    system.boot_cpus = boot_cpus
    return boot_cpus


def _set_target_cpus_switched_out(system, switched_out):
    for cpu in _get_target_cpus(system):
        cpu.switched_out = switched_out


def _get_switch_cpu_list(system):
    return list(zip(_get_boot_cpus(system), _get_target_cpus(system)))


def _checkpoint_at_switch(cpt_dir):
    os.makedirs(cpt_dir, exist_ok=True)
    print("Writing checkpoint: %s" % cpt_dir)
    _m5.core.serializeAll(cpt_dir)
    print("Checkpoint written: %s" % cpt_dir)


def _configure_linux_boot_addresses(workload, main_mem_base):
    workload.load_addr_offset = main_mem_base
    workload.dtb_addr = main_mem_base + 0x08000000
    workload.initrd_addr = workload.dtb_addr + 0x200000
    workload.cpu_release_addr = workload.dtb_addr - 8


def _uses_switch_boot(args):
    return not args.bare_metal and not _uses_restore(args)


def _uses_restore(args):
    return bool(getattr(args, "restore", None))


def create(args):
    """Create and configure the 32-core dual-chiplet CA-HA system."""

    target_cpu_class = cpu_types[args.cpu]
    use_switch_boot = _uses_switch_boot(args)
    boot_cpu_class = (
        _get_switch_boot_cpu_class() if use_switch_boot else target_cpu_class
    )

    mem_mode = boot_cpu_class.memory_mode()
    platform = _make_platform(_is_kvm_cpu(boot_cpu_class))

    if args.bare_metal:
        system = devices.ArmRubySystem(
            args.mem_size,
            mem_mode=mem_mode,
            platform=platform,
            workload=ArmFsWorkload(object_file=args.bare_metal),
        )
    else:
        system = devices.ArmRubySystem(
            args.mem_size,
            mem_mode=mem_mode,
            platform=platform,
            workload=ArmFsLinux(object_file=args.kernel),
        )

    system.mem_ranges = [AddrRange(start=0x200000000, size=args.mem_size)]

    system.cpu_cluster = [
        devices.ArmCpuCluster(
            system,
            NUM_CPUS,
            args.cpu_freq,
            "1.0V",
            target_cpu_class,
            None,  # L1I handled by Ruby/CHI
            None,  # L1D handled by Ruby/CHI
            None,  # L2 handled by Ruby/CHI
        )
    ]

    if use_switch_boot:
        _set_target_cpus_switched_out(system, True)

    _set_cpu_heartbeat(system, args.heartbeat_insts)

    if args.disk_image:
        image = CowDiskImage()
        image.child.image_file = args.disk_image
        system.pci_devices = [PciVirtIO(vio=VirtIOBlock(image=image))]
        for dev in system.pci_devices:
            system.attach_pci(dev)

    cpus = _get_target_cpus(system)

    if use_switch_boot:
        boot_cpus = _make_boot_cpus(
            system,
            boot_cpu_class,
            cpus,
            args.heartbeat_insts,
        )

    system.attach_io()

    Ruby.create_system(
        args,
        True,
        system,
        system.iobus,
        system._dma_ports,
        system.realview.bootmem,
        cpus,
    )
    for ctrl in getattr(system, "mem_ctrls", []):
        ctrl.static_frontend_latency = args.mem_frontend_latency
        ctrl.static_backend_latency = args.mem_backend_latency
    if use_switch_boot:
        system._ruby_cpu_port_targets = boot_cpus
    else:
        system._ruby_cpu_port_targets = cpus
    system.ruby.skip_cache_checkpoint_flush = (
        args.skip_ruby_cache_checkpoint_flush
    )

    if args.deadlock_threshold:
        for port in system.ruby._cpu_ports:
            port.deadlock_threshold = args.deadlock_threshold
        print("Sequencer deadlock_threshold = %d cycles"
              % args.deadlock_threshold)

    if _is_kvm_cpu(boot_cpu_class):
        _configure_kvm(system, boot_cpus, cpus)
    else:
        if _uses_restore(args):
            system.release = ArmDefaultRelease.for_kvm()
        _configure_cpu_affinity(system, cpus)

    block_size_bits = int(math.log(args.cacheline_size, 2))
    if (1 << block_size_bits) != args.cacheline_size:
        m5.fatal("--cacheline_size must be a power of 2")

    try:
        node_id_to_chiplet = cache_chiplet_map_from_route_nodes(system.ruby)
    except ValueError as exc:
        m5.fatal(str(exc))

    # Standard L1D-near execution (all-near): L1D resolves atomics locally via
    # normal ReadUnique coherence through L2 -> CA -> HA.
    for cpu in cpus:
        cpu.l1d.l1d_amo_policy = 0
        cpu.l1d.hnf_amo_policy = 0
        cpu.l1d.cache_block_size_bits = block_size_bits
        if hasattr(cpu, "l2"):
            cpu.l2.hnf_amo_policy = 0
            cpu.l2.cache_block_size_bits = block_size_bits

    ha_policy = HA_STASH_POLICIES[args.ha_stash_policy]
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
            cntrl.ha_stash_policy = ha_policy
            if 4 <= ha_policy <= 10:
                cntrl.sdm_sets = args.sdm_sets
                cntrl.sdm_window = args.sdm_window
            cntrl.ca_stash_policy = {"naive": 0, "invalid": 1, "cold": 2, "elastic": 3, "telum": 4}[args.ca_stash_policy]
            cntrl.ca_stash_cold_cycles = args.stash_cold_cycles

    for ca in getattr(system.ruby, "ca", []):
        for cntrl in ca.getAllControllers():
            cntrl.hnf_amo_policy = 0
            cntrl.cache_block_size_bits = block_size_bits
            cntrl.ha_stash_policy = ha_policy
            if ha_policy:
                # Attribute completed stash DCTs to the original die.
                cntrl.node_id_to_chiplet = node_id_to_chiplet
            if 4 <= ha_policy <= 10:
                cntrl.sdm_sets = args.sdm_sets
                cntrl.sdm_window = args.sdm_window
            cntrl.ca_stash_policy = {"naive": 0, "invalid": 1, "cold": 2, "elastic": 3, "telum": 4}[args.ca_stash_policy]
            cntrl.ca_stash_cold_cycles = args.stash_cold_cycles
            cntrl.cache.telum_stash = args.ca_stash_policy == "telum"

    print(
        "CA-HA 32-core FS: cpu=%s l1d=%s l2=%s ca_slice=%s "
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

    system.ruby.clk_domain = SrcClockDomain(
        clock=args.ruby_clock, voltage_domain=system.voltage_domain
    )

    system.connect()
    system.realview.setupBootLoader(system, SysPaths.binary)

    if args.bare_metal:
        # Preserve the existing bare-metal ELF link-address behavior.
        system.workload.load_addr_offset = 0
    else:
        _configure_linux_boot_addresses(
            system.workload, system.mem_ranges[0].start
        )

    system.terminal.outfile = "file"

    if args.dtb:
        system.workload.dtb_filename = args.dtb
    else:
        system.workload.dtb_filename = os.path.join(
            m5.options.outdir, "system.dtb"
        )
        system.generateDtb(system.workload.dtb_filename)

    if not args.bare_metal:
        if args.initrd:
            system.workload.initrd_filename = args.initrd

        kernel_cmd = [
            "earlycon=pl011,0x1c090000",
            "console=ttyAMA0",
            "loglevel=8",
            "lpj=19988480",
            "norandmaps",
            f"mem={args.mem_size}",
        ]
        if args.disk_image:
            kernel_cmd.append(f"root={args.root_device}")
            kernel_cmd.append("rw")
        if args.initrd:
            kernel_cmd.append("rdinit=/init")
        kernel_cmd.append("gem5_m5ops_mmio=1")
        if use_switch_boot:
            kernel_cmd.append("gem5_roi_checkpoint=1")
        kernel_cmd.append("iomem=relaxed")

        system.workload.command_line = " ".join(kernel_cmd)

    return system


def run(args, root):
    roi_switched = False
    slice_deadline = None
    if args.max_ticks and _uses_restore(args):
        slice_deadline = m5.curTick() + args.max_ticks
        print("Slice tick limit armed at restore: %d ticks" % args.max_ticks)

    while True:
        if slice_deadline is not None and m5.curTick() >= slice_deadline:
            print(f"Slice tick limit reached @ tick {m5.curTick()}")
            break

        if slice_deadline is not None:
            event = m5.simulate(slice_deadline - m5.curTick())
        else:
            event = m5.simulate()
        exit_msg = event.getCause()

        if exit_msg == "checkpoint":
            if not hasattr(root.system, "boot_cpus") or roi_switched:
                m5.fatal("unexpected checkpoint event")
            old_cpu_name = type(_get_boot_cpus(root.system)[0]).__name__
            print("ROI reached; switching from %s to %s CPU @ tick %d"
                  % (old_cpu_name, args.cpu, m5.curTick()))
            m5.switchCpus(root.system, _get_switch_cpu_list(root.system))
            roi_switched = True
            if args.checkpoint_at_switch:
                _checkpoint_at_switch(args.checkpoint_at_switch)
                sys.exit(0)
            m5.stats.reset()
            print("Stats reset after ROI CPU switch @ tick %d" % m5.curTick())
            if args.max_ticks:
                slice_deadline = m5.curTick() + args.max_ticks
            continue

        if exit_msg == "m5_exit instruction encountered":
            print(f"Simulation complete @ tick {m5.curTick()}")
            break

        print(f"{exit_msg} @ tick {m5.curTick()}")
        break

    sys.exit(event.getCode())


def main():
    parser = argparse.ArgumentParser(
        description="32-core dual-chiplet CA-HA ARM full-system simulation"
    )

    # System
    parser.add_argument("--kernel", type=str, default=None,
                        help="Path to kernel vmlinux (required unless --bare-metal)")
    parser.add_argument("--bare-metal", type=str, default=None,
                        help="Path to bare-metal ELF (linked at 0x80080000)")
    parser.add_argument("--initrd", type=str, default=None,
                        help="Path to initrd/initramfs (cpio.gz)")
    parser.add_argument("--disk-image", type=str, default=None,
                        help="Path to disk image (optional)")
    parser.add_argument("--dtb", type=str, default=None,
                        help="DTB file (auto-generated if omitted)")
    parser.add_argument("--root-device", type=str, default="/dev/vda1",
                        help="Root device for disk image")

    # CPU (locked to 32 cores across 2 dies)
    parser.add_argument("--cpu", choices=list(cpu_types.keys()),
                        default="o3", help="CPU model (default: o3)")
    parser.add_argument("--cpu-freq", type=str, default="3GHz",
                        help="CPU frequency (default: 3GHz)")
    parser.add_argument("--heartbeat-insts", type=int, default=0,
                        help="Print per-core heartbeat every N committed "
                             "instructions on timing/o3 CPUs; 0 disables")
    parser.add_argument("--checkpoint-at-switch", type=str, default=None,
                        help="Save a checkpoint immediately after KVM-to-CPU "
                             "switch and exit.")
    parser.add_argument("--restore", type=str, default=None,
                        help="Restore from a checkpoint directory.")
    parser.add_argument("--max-ticks", type=int, default=None,
                        help="Stop after this many ticks past ROI/restore.")
    parser.add_argument("--deadlock-threshold", type=int, default=None,
                        help="Sequencer deadlock threshold in Ruby cycles.")
    parser.add_argument("--skip-ruby-cache-checkpoint-flush",
                        action="store_true",
                        help="For checkpoint-at-switch only: serialize Ruby "
                             "without memWriteback/cache trace.")

    # Memory
    parser.add_argument("--mem-type", default="DDR5_4400_4x8",
                        choices=ObjectList.mem_list.get_names(),
                        help="Memory type (default: DDR5_4400_4x8)")
    parser.add_argument("--mem-ranks", type=int, default=None)
    parser.add_argument("--mem-size", type=str, default="8GiB",
                        help="Physical memory size (default: 8GiB)")
    parser.add_argument("--enable-dram-powerdown", action="store_true")
    parser.add_argument("--mem-channels-intlv", type=int, default=0)
    parser.add_argument("--mem-frontend-latency", default="26.5ns",
                        help="Static memory controller frontend latency (default: %(default)s)")
    parser.add_argument("--mem-backend-latency", default="26.5ns",
                        help="Static memory controller backend latency (default: %(default)s)")

    # Cache
    parser.add_argument("--l1d_size", type=str, default="64KiB")
    parser.add_argument("--l1i_size", type=str, default="64KiB")
    parser.add_argument("--l2_size", type=str, default="1MiB")
    parser.add_argument("--l3_size", type=str, default="1MiB",
                        help="Per-slice CA cache size (16 slices/die)")
    parser.add_argument("--l1d_assoc", type=int, default=4)
    parser.add_argument("--l1i_assoc", type=int, default=4)
    parser.add_argument("--l2_assoc", type=int, default=8)
    parser.add_argument("--l3_assoc", type=int, default=16)
    parser.add_argument("--ha-stash-policy", choices=tuple(HA_STASH_POLICIES), default="none")
    parser.add_argument("--sdm-sets", type=int, choices=(8, 16, 32, 64, 128), default=64,
                        help="Leader sets per group per CA slice")
    parser.add_argument("--sdm-window", type=int, default=1024,
                        help="CA window ends at this many leader reads or System leader fills")
    parser.add_argument("--ca-stash-policy", choices=("naive", "invalid", "cold", "elastic", "telum"), default="elastic")
    parser.add_argument("--stash-cold-cycles", type=int, default=200000)
    parser.add_argument("--cacheline_size", type=int, default=64)

    # D2D interconnect
    parser.add_argument("--d2d-link-latency", type=int, default=40,
                        help="One-way D2D latency in Ruby cycles (default: 40, 20 ns at 2 GHz)")
    parser.add_argument("--d2d-link-width", type=int, default=64,
                        help="Cross-die D2D flit width in bytes (default: 64)")

    Ruby.define_options(parser)
    args = parser.parse_args()
    ha_policy = HA_STASH_POLICIES[args.ha_stash_policy]
    if ha_policy >= 3 and args.ca_stash_policy != "telum":
        parser.error(f"{args.ha_stash_policy} HA Stash requires --ca-stash-policy telum")
    if ha_policy >= 4:
        if (args.cacheline_size != 64 or args.l3_assoc != 16 or
                toMemorySize(args.l3_size) != 1024 * 1024):
            parser.error("SDM and gate policies require 1MiB per CA slice, 16 ways and 64B cache lines")
        if ha_policy <= 10 and not 1 <= args.sdm_window <= 65536:
            parser.error("--sdm-window must be in [1, 65536]")

    if args.bare_metal:
        if args.kernel:
            parser.error("--bare-metal and --kernel are mutually exclusive")
        if args.initrd:
            parser.error("--bare-metal and --initrd are mutually exclusive")
    elif not args.kernel:
        parser.error("--kernel is required (unless --bare-metal is specified)")

    if args.heartbeat_insts < 0:
        parser.error("--heartbeat-insts must be a non-negative integer")
    if args.skip_ruby_cache_checkpoint_flush and not args.checkpoint_at_switch:
        parser.error("--skip-ruby-cache-checkpoint-flush requires "
                     "--checkpoint-at-switch")
    if args.d2d_link_latency < 1:
        parser.error("--d2d-link-latency must be >= 1")
    if args.d2d_link_width < 1:
        parser.error("--d2d-link-width must be >= 1")

    # Lock to 2-die 32-core CA-HA 4x12 mesh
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

    root = Root(full_system=True)
    root.system = create(args)

    _configure_kvm_quantum(root)

    if args.restore:
        m5.instantiate(args.restore)
    else:
        m5.instantiate()

    run(args, root)


if __name__ == "__m5_main__":
    main()
