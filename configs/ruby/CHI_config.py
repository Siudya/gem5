# Copyright (c) 2021-2024 Arm Limited
# All rights reserved.
#
# The license below extends only to copyright in the software and shall
# not be construed as granting a license to any other intellectual
# property including but not limited to intellectual property relating
# to a hardware implementation of the functionality of the software
# licensed hereunder.  You may use the software subject to the license
# terms below provided that you ensure that this notice is replicated
# unmodified and in its entirety in all distributions of the software,
# modified or unmodified, in source code or in binary form.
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
Definitions for CHI nodes and controller types. These are used by
create_system in configs/ruby/CHI.py or may be used in custom configuration
scripts. When used with create_system, the user may provide an additional
configuration file as the --chi-config parameter to specialize the classes
defined here.

When using the CustomMesh topology, --chi-config must be provided with
specialization of the NoC_Param classes defining the NoC dimensions and
node to router binding. See configs/example/noc_config/2x4.py for an example.
"""

import math

import m5
from m5.objects import *


# Declare caches and controller types used by the protocol
# Notice tag and data accesses are not concurrent, so the a cache hit
# latency = tag + data + response latencies.
# Default response latencies are 1 cy for all controllers.
# For L1 controllers the mandatoryQueue enqueue latency is always 1 cy and
# this is deducted from the initial tag read latency for sequencer requests
# dataAccessLatency may be set to 0 if one wants to consider parallel
# data and tag lookups
class L1ICache(RubyCache):
    dataAccessLatency = 1
    tagAccessLatency = 1


class L1DCache(RubyCache):
    dataAccessLatency = 2
    tagAccessLatency = 1


class L2Cache(RubyCache):
    dataAccessLatency = 6
    tagAccessLatency = 2


class AANCache(RubyCache):
    dataAccessLatency = 6
    tagAccessLatency = 2
    size = "4KiB"
    assoc = 4


class Versions:
    """
    Helper class to obtain unique ids for a given controller class.
    These are passed as the 'version' parameter when creating the controller.
    """

    _seqs = 0

    @classmethod
    def getSeqId(cls):
        val = cls._seqs
        cls._seqs += 1
        return val

    _version = {}

    @classmethod
    def getVersion(cls, tp):
        if tp not in cls._version:
            cls._version[tp] = 0
        val = cls._version[tp]
        cls._version[tp] = val + 1
        return val


class NoC_Params:
    """
    Default parameters for the interconnect. The value of data_width is
    also used to set the data_channel_size for all CHI controllers.
    (see configs/ruby/CHI.py)
    """

    router_link_latency = 1
    node_link_latency = 1
    router_latency = 1
    router_buffer_size = 4
    cntrl_msg_size = 8
    data_width = 32
    cross_links = []
    cross_link_latency = 0


class AddrMap:
    """
    Optional interleaved address-map override for topology-defined HNF/SNF
    nodes. If a field is left as None, the default mapping for that field is
    preserved.
    """

    def __init__(self, intlv_low_bit=None, xor_low_bit=None):
        self.intlv_low_bit = intlv_low_bit
        self.xor_low_bit = xor_low_bit


def resolve_addr_map(
    addr_map, num_nodes, cache_line_size, default_xor_low_bit, owner
):
    if num_nodes < 1:
        m5.fatal("%s addr_map requires at least one node", owner)
    if num_nodes & (num_nodes - 1):
        m5.fatal(
            "%s addr_map requires a power-of-two node count, got %d",
            owner, num_nodes
        )

    intlv_bits = int(math.log(num_nodes, 2))
    cache_line_low_bit = int(math.log(cache_line_size, 2))
    intlv_low_bit = cache_line_low_bit
    xor_low_bit = default_xor_low_bit

    if addr_map is not None:
        if not isinstance(addr_map, AddrMap):
            m5.fatal(
                "%s addr_map must be a CHI_config.AddrMap instance",
                owner
            )
        if addr_map.intlv_low_bit is not None:
            intlv_low_bit = int(addr_map.intlv_low_bit)
        if addr_map.xor_low_bit is not None:
            xor_low_bit = int(addr_map.xor_low_bit)

    if intlv_low_bit < 0:
        m5.fatal("%s addr_map intlv_low_bit must be >= 0", owner)
    if intlv_low_bit < cache_line_low_bit:
        m5.fatal(
            "%s addr_map intlv_low_bit (%d) must be >= cache line bit (%d)",
            owner, intlv_low_bit, cache_line_low_bit
        )

    if xor_low_bit is None:
        xor_low_bit = 0
    if xor_low_bit < 0:
        m5.fatal("%s addr_map xor_low_bit must be >= 0", owner)

    intlv_high_bit = intlv_low_bit + intlv_bits - 1
    xor_high_bit = xor_low_bit + intlv_bits - 1 if xor_low_bit == 0 else 0

    return {
        "intlv_low_bit": intlv_low_bit,
        "intlv_bits": intlv_bits,
        "intlv_high_bit": intlv_high_bit,
        "xor_low_bit": xor_low_bit,
        "xor_high_bit": xor_high_bit,
    }


class CHI_Node(SubSystem):
    """
    Base class with common functions for setting up Cache or Memory
    controllers that are part of a CHI RNF, RNFI, HNF, or SNF nodes.
    Notice getNetworkSideControllers and getAllControllers must be implemented
    in the derived classes.
    """

    class NoC_Params:
        """
        NoC config. parameters and bindings required for CustomMesh topology.

        Maps 'num_nodes_per_router' CHI nodes to each router provided in
        'router_list'. This assumes len(router_list)*num_nodes_per_router
        equals the number of nodes
        If 'num_nodes_per_router' is left undefined, we circulate around
        'router_list' until all nodes are mapped.
        See 'distributeNodes' in configs/topologies/CustomMesh.py
        """

        num_nodes_per_router = None
        router_list = None

    def __init__(self, ruby_system):
        super().__init__()
        self._ruby_system = ruby_system
        self._network = ruby_system.network

    def getNetworkSideControllers(self):
        """
        Returns all ruby controllers that need to be connected to the
        network
        """
        raise NotImplementedError()

    def getAllControllers(self):
        """
        Returns all ruby controllers associated with this node
        """
        raise NotImplementedError()

    def setDownstream(self, cntrls):
        """
        Sets cntrls as the downstream list of all controllers in this node
        """
        for c in self.getNetworkSideControllers():
            c.downstream_destinations = cntrls

    def connectController(self, cntrl):
        """
        Creates and configures the messages buffers for the CHI input/output
        ports that connect to the network
        """
        cntrl.reqOut = MessageBuffer()
        cntrl.rspOut = MessageBuffer()
        cntrl.snpOut = MessageBuffer()
        cntrl.datOut = MessageBuffer()
        cntrl.reqIn = MessageBuffer()
        cntrl.rspIn = MessageBuffer()
        cntrl.snpIn = MessageBuffer()
        cntrl.datIn = MessageBuffer()

        # All CHI ports are always connected to the network.
        # Controllers that are not part of the getNetworkSideControllers list
        # still communicate using internal routers, thus we need to wire-up the
        # ports
        cntrl.reqOut.out_port = self._network.in_port
        cntrl.rspOut.out_port = self._network.in_port
        cntrl.snpOut.out_port = self._network.in_port
        cntrl.datOut.out_port = self._network.in_port
        cntrl.reqIn.in_port = self._network.out_port
        cntrl.rspIn.in_port = self._network.out_port
        cntrl.snpIn.in_port = self._network.out_port
        cntrl.datIn.in_port = self._network.out_port


class TriggerMessageBuffer(MessageBuffer):
    """
    MessageBuffer for triggering internal controller events.
    These buffers should not be affected by the Ruby tester randomization
    and allow poping messages enqueued in the same cycle.
    """

    randomization = "disabled"
    allow_zero_latency = True


class OrderedTriggerMessageBuffer(TriggerMessageBuffer):
    ordered = True


class MemCtrlMessageBuffer(MessageBuffer):
    """
    MessageBuffer exchanging messages with the memory
    These buffers should also not be affected by the Ruby tester randomization.
    """

    randomization = "disabled"
    ordered = True


class Base_CHI_Cache_Controller(CHI_Cache_Controller):
    """
    Default parameters for a Cache controller
    The Cache_Controller can also be used as a DMA requester or as
    a pure directory if all cache allocation policies are disabled.
    """

    def __init__(self, ruby_system):
        super().__init__(
            version=Versions.getVersion(CHI_Cache_Controller),
            ruby_system=ruby_system,
            mandatoryQueue=MessageBuffer(),
            prefetchQueue=MessageBuffer(),
            triggerQueue=TriggerMessageBuffer(),
            retryTriggerQueue=OrderedTriggerMessageBuffer(),
            replTriggerQueue=OrderedTriggerMessageBuffer(),
            reqRdy=TriggerMessageBuffer(),
            snpRdy=TriggerMessageBuffer(),
        )
        # Set somewhat large number since we really a lot on internal
        # triggers. To limit the controller performance, tweak other
        # params such as: input port buffer size, cache banks, and output
        # port latency
        self.transitions_per_cycle = 1024
        # This should be set to true in the data cache controller to enable
        # timeouts on unique lines when a store conditional fails
        self.sc_lock_enabled = False
        # Cycles charged by the local ALU for every atomic RMW executed at
        # this controller (near L1/L2, centralized HN-F, delegated owner,
        # and AAN alike). The SLICC default of 0 makes atomics compute-free.
        self.atomic_op_latency = 3
        self.is_CA = False
        self.caha_chiplet_id = -1
        self.caha_slice_id = -1
        self.ha_stash_policy = 0
        self.ca_stash_policy = 3
        self.ca_stash_cold_cycles = 200000


class CHI_L1Controller(Base_CHI_Cache_Controller):
    """
    Default parameters for a L1 Cache controller
    """

    def __init__(self, ruby_system, sequencer, cache, prefetcher):
        super().__init__(ruby_system)
        self.sequencer = sequencer
        self.cache = cache
        self.prefetcher = prefetcher
        self.use_prefetcher = prefetcher != NULL
        self.send_evictions = True
        self.is_HN = False
        self.enable_DMT = False
        self.enable_DCT = False
        # Strict inclusive MOESI
        self.allow_SD = True
        self.alloc_on_seq_acc = True
        self.alloc_on_seq_line_write = False
        self.alloc_on_readshared = True
        self.alloc_on_readunique = True
        self.alloc_on_readonce = True
        self.alloc_on_writeback = True
        self.alloc_on_atomic = False
        self.dealloc_on_unique = False
        self.dealloc_on_shared = False
        self.dealloc_backinv_unique = True
        self.dealloc_backinv_shared = True
        # Some reasonable default TBE params
        self.number_of_TBEs = 16
        self.number_of_repl_TBEs = 16
        self.number_of_snoop_TBEs = 4
        self.number_of_DVM_TBEs = 16
        self.number_of_DVM_snoop_TBEs = 4

        self.unify_repl_TBEs = False


class CHI_L2Controller(Base_CHI_Cache_Controller):
    """
    Default parameters for a L2 Cache controller
    """

    def __init__(self, ruby_system, cache, prefetcher):
        super().__init__(ruby_system)
        self.sequencer = NULL
        self.cache = cache
        self.prefetcher = prefetcher
        self.use_prefetcher = prefetcher != NULL
        self.allow_SD = True
        self.is_HN = False
        self.is_L2 = True
        self.enable_DMT = False
        self.enable_DCT = False
        self.send_evictions = False
        # Strict inclusive MOESI
        self.alloc_on_seq_acc = False
        self.alloc_on_seq_line_write = False
        self.alloc_on_readshared = True
        self.alloc_on_readunique = True
        self.alloc_on_readonce = True
        self.alloc_on_writeback = True
        self.alloc_on_atomic = False
        self.dealloc_on_unique = False
        self.dealloc_on_shared = False
        self.dealloc_backinv_unique = True
        self.dealloc_backinv_shared = True
        # Some reasonable default TBE params
        self.number_of_TBEs = 32
        self.number_of_repl_TBEs = 32
        self.number_of_snoop_TBEs = 16
        self.number_of_DVM_TBEs = 1  # should not receive any dvm
        self.number_of_DVM_snoop_TBEs = 1  # should not receive any dvm
        self.unify_repl_TBEs = False


class CHI_AANController(Base_CHI_Cache_Controller):
    """
    Cache controller for an AMO Aggregation Node.
    """

    def __init__(self, ruby_system, cache, prefetcher):
        super().__init__(ruby_system)
        self.sequencer = NULL
        self.cache = cache
        self.prefetcher = prefetcher
        self.use_prefetcher = prefetcher != NULL
        self.allow_SD = False
        self.is_HN = False
        self.is_AAN = True
        self.enable_DMT = False
        self.enable_DCT = False
        self.send_evictions = False
        self.alloc_on_seq_acc = False
        self.alloc_on_seq_line_write = False
        self.alloc_on_readshared = False
        self.alloc_on_readunique = True
        self.alloc_on_readonce = False
        self.alloc_on_writeback = True
        self.alloc_on_atomic = False
        self.dealloc_on_unique = False
        self.dealloc_on_shared = False
        self.dealloc_backinv_unique = True
        self.dealloc_backinv_shared = True
        self.number_of_TBEs = 32
        self.number_of_repl_TBEs = 32
        self.number_of_snoop_TBEs = 16
        self.number_of_DVM_TBEs = 1
        self.number_of_DVM_snoop_TBEs = 1
        self.unify_repl_TBEs = False


class CHI_HNFController(Base_CHI_Cache_Controller):
    """
    Default parameters for a coherent home node (HNF) cache controller
    """

    def __init__(self, ruby_system, cache, prefetcher, addr_ranges):
        super().__init__(ruby_system)
        self.sequencer = NULL
        self.cache = cache
        self.prefetcher = prefetcher
        self.use_prefetcher = prefetcher != NULL
        self.addr_ranges = addr_ranges
        self.allow_SD = True
        self.is_HN = True
        self.enable_DMT = True
        self.enable_DCT = True
        self.send_evictions = False
        # MOESI / Mostly inclusive for shared / Exclusive for unique
        self.alloc_on_seq_acc = False
        self.alloc_on_seq_line_write = False
        self.alloc_on_readshared = True
        self.alloc_on_readunique = False
        self.alloc_on_readonce = True
        self.alloc_on_writeback = True
        self.alloc_on_atomic = True
        self.dealloc_on_unique = True
        self.dealloc_on_shared = False
        self.dealloc_backinv_unique = False
        self.dealloc_backinv_shared = False
        # Some reasonable default TBE params
        self.number_of_TBEs = 32
        self.number_of_repl_TBEs = 32
        self.number_of_snoop_TBEs = 1  # should not receive any snoop
        self.number_of_DVM_TBEs = 1  # should not receive any dvm
        self.number_of_DVM_snoop_TBEs = 1  # should not receive any dvm
        self.unify_repl_TBEs = False


class CHI_CAController(Base_CHI_Cache_Controller):
    """
    CA: chiplet-local shared cache. Non-home node; downstream points to the
    global HA list. Uses HNF-style cache policy (mostly inclusive for shared,
    exclusive for unique).
    """

    def __init__(self, ruby_system, cache):
        super().__init__(ruby_system)
        self.sequencer = NULL
        self.cache = cache
        self.prefetcher = NULL
        self.use_prefetcher = False
        self.allow_SD = True
        self.is_HN = False
        self.enable_DMT = False
        self.enable_DCT = False
        self.send_evictions = False
        self.alloc_on_seq_acc = False
        self.alloc_on_seq_line_write = False
        self.alloc_on_readshared = True
        self.alloc_on_readunique = False   # exclusive for unique (HNF policy)
        self.alloc_on_readonce = True
        self.alloc_on_writeback = True
        self.alloc_on_atomic = False
        self.dealloc_on_unique = True      # drop CA copy when granting unique upstream
        self.dealloc_on_shared = False
        self.dealloc_backinv_unique = False
        self.dealloc_backinv_shared = False
        self.number_of_TBEs = 32
        self.number_of_repl_TBEs = 32
        self.number_of_snoop_TBEs = 16
        self.number_of_DVM_TBEs = 1
        self.number_of_DVM_snoop_TBEs = 1
        self.unify_repl_TBEs = False


class CHI_HAController(Base_CHI_Cache_Controller):
    """
    HA: global directory and coherence coordinator. No data cache.
    is_HN=True; downstream points to the SNF list.
    """

    def __init__(self, ruby_system, cache, addr_ranges):
        super().__init__(ruby_system)
        self.sequencer = NULL
        self.cache = cache
        self.prefetcher = NULL
        self.use_prefetcher = False
        self.addr_ranges = addr_ranges
        self.allow_SD = True
        self.is_HN = True
        self.enable_DMT = True
        self.enable_DCT = True
        self.send_evictions = False
        # HA carries no data; disable all data allocation
        self.alloc_on_seq_acc = False
        self.alloc_on_seq_line_write = False
        self.alloc_on_readshared = False
        self.alloc_on_readunique = False
        self.alloc_on_readonce = False
        self.alloc_on_writeback = False
        self.alloc_on_atomic = False
        self.dealloc_on_unique = True   # spec §3.2.2: drop directory entry when granting Unique
        self.dealloc_on_shared = False
        self.dealloc_backinv_unique = False
        self.dealloc_backinv_shared = False
        self.number_of_TBEs = 32
        self.number_of_repl_TBEs = 32
        self.number_of_snoop_TBEs = 1
        self.number_of_DVM_TBEs = 1
        self.number_of_DVM_snoop_TBEs = 1
        self.unify_repl_TBEs = False


class CHI_MNController(CHI_MiscNode_Controller):
    """
    Default parameters for a Misc Node
    """

    def __init__(
        self, ruby_system, addr_range, l1d_caches, early_nonsync_comp
    ):
        super().__init__(
            version=Versions.getVersion(CHI_MiscNode_Controller),
            ruby_system=ruby_system,
            mandatoryQueue=MessageBuffer(),
            triggerQueue=TriggerMessageBuffer(),
            retryTriggerQueue=TriggerMessageBuffer(),
            schedRspTriggerQueue=TriggerMessageBuffer(),
            reqRdy=TriggerMessageBuffer(),
            snpRdy=TriggerMessageBuffer(),
        )
        # Set somewhat large number since we really a lot on internal
        # triggers. To limit the controller performance, tweak other
        # params such as: input port buffer size, cache banks, and output
        # port latency
        self.transitions_per_cycle = 1024
        self.addr_ranges = [addr_range]
        # 16 total transaction buffer entries, but 1 is reserved for DVMNonSync
        self.number_of_DVM_TBEs = 16
        self.number_of_non_sync_TBEs = 1
        self.early_nonsync_comp = early_nonsync_comp

        # "upstream_destinations" = targets for DVM snoops
        self.upstream_destinations = l1d_caches


class CHI_DMAController(Base_CHI_Cache_Controller):
    """
    Default parameters for a DMA controller
    """

    def __init__(self, ruby_system, sequencer):
        super().__init__(ruby_system)
        self.sequencer = sequencer

        class DummyCache(RubyCache):
            dataAccessLatency = 0
            tagAccessLatency = 1
            size = "128"
            assoc = 1

        self.prefetcher = NULL
        self.use_prefetcher = False
        self.cache = DummyCache()
        self.sequencer.dcache = NULL
        # All allocations are false
        # Deallocations are true (don't really matter)
        self.allow_SD = False
        self.is_HN = False
        self.enable_DMT = False
        self.enable_DCT = False
        self.alloc_on_seq_acc = False
        self.alloc_on_seq_line_write = False
        self.alloc_on_readshared = False
        self.alloc_on_readunique = False
        self.alloc_on_readonce = False
        self.alloc_on_writeback = False
        self.alloc_on_atomic = False
        self.dealloc_on_unique = False
        self.dealloc_on_shared = False
        self.dealloc_backinv_unique = False
        self.dealloc_backinv_shared = False
        self.send_evictions = False
        self.number_of_TBEs = 16
        self.number_of_repl_TBEs = 1
        self.number_of_snoop_TBEs = 1  # should not receive any snoop
        self.number_of_DVM_TBEs = 1  # should not receive any dvm
        self.number_of_DVM_snoop_TBEs = 1  # should not receive any dvm
        self.unify_repl_TBEs = False


class CPUSequencerWrapper:
    """
    Other generic configuration scripts assume a matching number of sequencers
    and cpus. This wraps the instruction and data sequencer so they are
    compatible with the other scripts. This assumes all scripts are using
    connectCpuPorts/connectIOPorts to bind ports
    """

    def __init__(self, iseq, dseq):
        # use this style due to __setattr__ override below
        self.__dict__["inst_seq"] = iseq
        self.__dict__["data_seq"] = dseq
        self.__dict__["support_data_reqs"] = True
        self.__dict__["support_inst_reqs"] = True
        # Compatibility with certain scripts that wire up ports
        # without connectCpuPorts
        self.__dict__["in_ports"] = dseq.in_ports

    def connectCpuPorts(self, cpu):
        assert isinstance(cpu, BaseCPU)
        cpu.icache_port = self.inst_seq.in_ports
        for p in cpu._cached_ports:
            if str(p) != "icache_port":
                exec(f"cpu.{p} = self.data_seq.in_ports")
        cpu.connectUncachedPorts(
            self.data_seq.in_ports, self.data_seq.interrupt_out_port
        )

    def connectIOPorts(self, piobus):
        self.data_seq.connectIOPorts(piobus)

    def __setattr__(self, name, value):
        setattr(self.inst_seq, name, value)
        setattr(self.data_seq, name, value)


class CHI_RNF(CHI_Node):
    """
    Defines a CHI request node.
    Notice all contollers and sequencers are set as children of the cpus, so
    this object acts more like a proxy for seting things up and has no topology
    significance unless the cpus are set as its children at the top level
    """

    def __init__(
        self,
        cpus,
        ruby_system,
        l1Icache_type,
        l1Dcache_type,
        cache_line_size,
        l1Iprefetcher_type=None,
        l1Dprefetcher_type=None,
    ):
        super().__init__(ruby_system)

        self._block_size_bits = int(math.log(cache_line_size, 2))

        # All sequencers and controllers
        self._seqs = []
        self._cntrls = []

        # Last level controllers in this node, i.e., the ones that will send
        # requests to the home nodes
        self._ll_cntrls = []

        self._cpus = cpus

        # First creates L1 caches and sequencers
        for cpu in self._cpus:
            cpu.inst_sequencer = RubySequencer(
                version=Versions.getSeqId(), ruby_system=ruby_system
            )
            cpu.data_sequencer = RubySequencer(
                version=Versions.getSeqId(), ruby_system=ruby_system
            )

            self._seqs.append(
                CPUSequencerWrapper(cpu.inst_sequencer, cpu.data_sequencer)
            )

            # caches
            l1i_cache = l1Icache_type(
                start_index_bit=self._block_size_bits, is_icache=True
            )

            l1d_cache = l1Dcache_type(
                start_index_bit=self._block_size_bits, is_icache=False
            )

            # prefetcher wrappers
            if l1Iprefetcher_type != None:
                l1i_pf = l1Iprefetcher_type()
            else:
                l1i_pf = NULL

            if l1Dprefetcher_type != None:
                l1d_pf = l1Dprefetcher_type()
            else:
                l1d_pf = NULL

            # cache controllers
            cpu.l1i = CHI_L1Controller(
                ruby_system, cpu.inst_sequencer, l1i_cache, l1i_pf
            )

            cpu.l1d = CHI_L1Controller(
                ruby_system, cpu.data_sequencer, l1d_cache, l1d_pf
            )

            cpu.inst_sequencer.dcache = NULL
            cpu.data_sequencer.dcache = cpu.l1d.cache

            cpu.l1d.sc_lock_enabled = True

            cpu._ll_cntrls = [cpu.l1i, cpu.l1d]
            for c in cpu._ll_cntrls:
                self._cntrls.append(c)
                self.connectController(c)
                self._ll_cntrls.append(c)

    def getSequencers(self):
        return self._seqs

    def getAllControllers(self):
        return self._cntrls

    def getNetworkSideControllers(self):
        return self._cntrls

    def setDownstream(self, cntrls):
        for c in self._ll_cntrls:
            c.downstream_destinations = cntrls

    def getCpus(self):
        return self._cpus

    # Adds a private L2 for each cpu
    def addPrivL2Cache(self, cache_type, pf_type=None):
        self._ll_cntrls = []
        for cpu in self._cpus:
            l2_cache = cache_type(
                start_index_bit=self._block_size_bits, is_icache=False
            )

            if pf_type != None:
                l2_pf = pf_type()
            else:
                l2_pf = NULL

            cpu.l2 = CHI_L2Controller(self._ruby_system, l2_cache, l2_pf)

            self._cntrls.append(cpu.l2)
            self.connectController(cpu.l2)

            self._ll_cntrls.append(cpu.l2)

            for c in cpu._ll_cntrls:
                c.downstream_destinations = [cpu.l2]
            cpu._ll_cntrls = [cpu.l2]

    @classmethod
    def generate(cls, options, ruby_system, cpus):
        rnfs = [
            cls(
                [cpu],
                ruby_system,
                L1ICache(size=options.l1i_size, assoc=options.l1i_assoc),
                L1DCache(size=options.l1d_size, assoc=options.l1d_assoc),
                options.cacheline_size,
            )
            for cpu in cpus
        ]
        for rnf in rnfs:
            rnf.addPrivL2Cache(
                L2Cache(size=options.l2_size, assoc=options.l2_assoc)
            )
        return rnfs


class CHI_AAN(CHI_Node):
    """
    Encapsulates RN-F-like AMO Aggregation Node controllers.
    """

    class NoC_Params(CHI_Node.NoC_Params):
        router_list = []
        num_nodes = None

    def __init__(
        self,
        aan_idx,
        ruby_system,
        cache_type,
        cache_line_size,
        prefetcher_type=None,
    ):
        super().__init__(ruby_system)
        self._aan_idx = aan_idx
        self._block_size_bits = int(math.log(cache_line_size, 2))

        aan_cache = cache_type(
            start_index_bit=self._block_size_bits, is_icache=False
        )
        if prefetcher_type != None:
            aan_pf = prefetcher_type()
        else:
            aan_pf = NULL

        self._cntrl = CHI_AANController(ruby_system, aan_cache, aan_pf)
        self.cntrl = self._cntrl
        self.connectController(self._cntrl)

    def getAllControllers(self):
        return [self._cntrl]

    def getNetworkSideControllers(self):
        return [self._cntrl]

    def setDownstream(self, cntrls):
        self._cntrl.downstream_destinations = cntrls

    @classmethod
    def generate(cls, options, ruby_system, cpus):
        router_list = getattr(cls.NoC_Params, "router_list", []) or []
        num_nodes = getattr(cls.NoC_Params, "num_nodes", None)
        if num_nodes is None:
            num_nodes = len(router_list)
        # --aan-cache-kib ablation override (default: AANCache class value)
        cache_kib = getattr(options, "aan_cache_kib", None)
        if cache_kib:
            cache_type = type(
                f"AANCache{cache_kib}K",
                (AANCache,),
                {
                    "size": f"{cache_kib}KiB",
                    # Keep 64 sets max: grow associativity past 16KiB.
                    "assoc": 4 if cache_kib <= 16 else 4 * cache_kib // 16,
                },
            )
        else:
            cache_type = AANCache
        return [
            cls(i, ruby_system, cache_type, options.cacheline_size)
            for i in range(num_nodes)
        ]


class CHI_HNF(CHI_Node):
    """
    Encapsulates an HNF cache/directory controller.
    Before the first controller is created, the class method
    CHI_HNF.createAddrRanges must be called before creating any CHI_HNF object
    to set-up the interleaved address ranges used by the HNFs
    """

    class NoC_Params(CHI_Node.NoC_Params):
        """HNFs may also define the 'pairing' parameter to allow pairing"""

        pairing = None
        addr_map = None

    _addr_ranges = {}

    @classmethod
    def createAddrRanges(cls, sys_mem_ranges, cache_line_size, hnfs, addr_map=None):
        # Create the HNFs interleaved addr ranges
        resolved_map = resolve_addr_map(
            addr_map, len(hnfs), cache_line_size, 0, "HNF"
        )
        intlv_high_bit = resolved_map["intlv_high_bit"]
        intlv_bits = resolved_map["intlv_bits"]
        xor_high_bit = resolved_map["xor_high_bit"]
        for i, hnf in enumerate(hnfs):
            ranges = []
            for r in sys_mem_ranges:
                addr_range = AddrRange(
                    r.start,
                    size=r.size(),
                    intlvHighBit=intlv_high_bit,
                    xorHighBit=xor_high_bit,
                    intlvBits=intlv_bits,
                    intlvMatch=i,
                )
                ranges.append(addr_range)
            cls._addr_ranges[hnf] = (ranges, intlv_high_bit)

    @classmethod
    def getAddrRanges(cls, hnf_idx):
        assert len(cls._addr_ranges) != 0
        return cls._addr_ranges[hnf_idx]

    @classmethod
    def setAddrRanges(cls, hnf_idx, addr_ranges, start_index_bit):
        assert len(addr_ranges) >= 1
        assert start_index_bit > 0
        cls._addr_ranges[hnf_idx] = (addr_ranges, start_index_bit - 1)

    # The CHI controller can be a child of this object or another if
    # 'parent' if specified
    def __init__(self, hnf_idx, ruby_system, llcache_type, parent):
        super().__init__(ruby_system)

        addr_ranges, intlvHighBit = self.getAddrRanges(hnf_idx)
        # All ranges should have the same interleaving
        assert len(addr_ranges) >= 1

        ll_cache = llcache_type(start_index_bit=intlvHighBit + 1)
        self._cntrl = CHI_HNFController(
            ruby_system, ll_cache, NULL, addr_ranges
        )

        if parent == None:
            self.cntrl = self._cntrl
        else:
            parent.cntrl = self._cntrl

        self.connectController(self._cntrl)

    def getAllControllers(self):
        return [self._cntrl]

    def getNetworkSideControllers(self):
        return [self._cntrl]


class CHI_CA(CHI_Node):
    """
    CA node: local shared cache, one per chiplet slice (32 total in dual-chiplet).
    Non-home; downstream is set to the global HA list by CHI.py.
    PA[9:6] selects the slice, so the data array uses start_index_bit=10.
    """

    class NoC_Params(CHI_Node.NoC_Params):
        pass

    # CA slice-select: PA[9:6] (4 bits, 16 slices per chiplet). Each CA
    # advertises only its own slice range to prevent downstreamAddrMap collisions.
    _CA_MASK_BITS = (6, 7, 8, 9)

    def __init__(self, ca_idx, ruby_system, cache_type, sys_mem_ranges):
        super().__init__(ruby_system)
        # Skip PA[9:6] (the slice-select bits) in set-index computation
        ca_cache = cache_type(start_index_bit=10, is_icache=False)
        self._cntrl = CHI_CAController(ruby_system, ca_cache)
        self._cntrl.is_CA = True
        self._cntrl.caha_chiplet_id = ca_idx // 16
        self._cntrl.caha_slice_id = ca_idx % 16

        # ca_idx mod 16 gives the slice within the chiplet; die-0 and die-1 CAs
        # of the same slice are reached via separate per-die downstream lists.
        slice_id = ca_idx % 16
        addr_ranges = []
        for r in sys_mem_ranges:
            addr_ranges.append(
                AddrRange(
                    r.start,
                    size=r.size(),
                    masks=[1 << bit for bit in self._CA_MASK_BITS],
                    intlvMatch=slice_id,
                )
            )
        self._cntrl.addr_ranges = addr_ranges

        self.cntrl = self._cntrl
        self.connectController(self._cntrl)

    def getAllControllers(self):
        return [self._cntrl]

    def getNetworkSideControllers(self):
        return [self._cntrl]

    @classmethod
    def generate(cls, options, ruby_system, cpus):
        router_list = getattr(cls.NoC_Params, "router_list", None) or []
        num_ca = getattr(cls.NoC_Params, "num_nodes", len(router_list))

        class _CACache(RubyCache):
            dataAccessLatency = 10
            tagAccessLatency = 2
            size = options.l3_size
            assoc = options.l3_assoc

        sys_mem_ranges = getattr(cls, "_sys_mem_ranges", None)
        if sys_mem_ranges is None:
            m5.fatal(
                "CHI_CA.createAddrRanges must be called before CHI_CA.generate"
            )

        return [
            cls(i, ruby_system, _CACache, sys_mem_ranges)
            for i in range(num_ca)
        ]

    @classmethod
    def createAddrRanges(cls, sys_mem_ranges, cache_line_size, unused=None):
        # Exclude boot ROM; CA's downstream (HA) only covers main memory.
        MAIN_MEM_BASE = 0x200000000
        cls._sys_mem_ranges = [
            r for r in sys_mem_ranges if int(r.start) >= MAIN_MEM_BASE
        ]


class CHI_HA(CHI_HNF):
    """
    HA node: global directory and coherence coordinator, no data cache.
    Inherits HNF address-range management. Uses CHI_HAController.
    """

    # Separate addr-range dict from CHI_HNF
    _addr_ranges = {}

    def __init__(self, ha_idx, ruby_system, parent):
        # Bypass CHI_HNF.__init__ (which creates CHI_HNFController); call
        # CHI_Node.__init__ directly and build CHI_HAController instead.
        CHI_Node.__init__(self, ruby_system)

        addr_ranges, intlvHighBit = self.getAddrRanges(ha_idx)
        assert len(addr_ranges) >= 1

        class _HADummyCache(RubyCache):
            dataAccessLatency = 0
            tagAccessLatency = 2
            # Smallest legal cache: 2 sets, never allocated (all alloc_on_* False).
            size = "128B"
            assoc = 1
            block_size = "64B"
            start_index_bit = 11

        ll_cache = _HADummyCache()
        self._cntrl = CHI_HAController(ruby_system, ll_cache, addr_ranges)
        self._cntrl.is_CA = False
        self._cntrl.caha_chiplet_id = ha_idx // 16
        self._cntrl.caha_slice_id = ha_idx % 16

        if parent is None:
            self.cntrl = self._cntrl
        else:
            parent.cntrl = self._cntrl

        self.connectController(self._cntrl)


class CHI_MN(CHI_Node):
    """
    Encapsulates a Misc Node controller.
    """

    class NoC_Params(CHI_Node.NoC_Params):
        """HNFs may also define the 'pairing' parameter to allow pairing"""

        pairing = None

    # The CHI controller can be a child of this object or another if
    # 'parent' if specified
    def __init__(self, ruby_system, l1d_caches, early_nonsync_comp=False):
        super().__init__(ruby_system)

        # MiscNode has internal address range starting at 0
        addr_range = AddrRange(0, size="1KiB")

        self._cntrl = CHI_MNController(
            ruby_system, addr_range, l1d_caches, early_nonsync_comp
        )

        self.cntrl = self._cntrl

        self.connectController(self._cntrl)

    def connectController(self, cntrl):
        CHI_Node.connectController(self, cntrl)

    def getAllControllers(self):
        return [self._cntrl]

    def getNetworkSideControllers(self):
        return [self._cntrl]

    @classmethod
    def generate(cls, options, ruby_system, cpus):
        """
        Creates one Misc Node
        """
        return [cls(ruby_system, [cpu.l1d for cpu in cpus])]


class CHI_SNF_Base(CHI_Node):
    """
    Creates CHI node controllers for the memory controllers
    """

    class NoC_Params(CHI_Node.NoC_Params):
        addr_map = None

    # The CHI controller can be a child of this object or another if
    # 'parent' if specified
    def __init__(self, ruby_system, parent):
        super().__init__(ruby_system)

        self._cntrl = CHI_Memory_Controller(
            version=Versions.getVersion(CHI_Memory_Controller),
            ruby_system=ruby_system,
            triggerQueue=TriggerMessageBuffer(),
            responseFromMemory=MemCtrlMessageBuffer(),
            requestToMemory=MemCtrlMessageBuffer(),
            reqRdy=TriggerMessageBuffer(),
            transitions_per_cycle=1024,
        )

        # The Memory_Controller implementation deallocates the TBE for
        # write requests when they are queue up to memory. The size of this
        # buffer must be limited to prevent unlimited outstanding writes.
        self._cntrl.requestToMemory.buffer_size = (
            int(self._cntrl.to_memory_controller_latency) + 1
        )

        self.connectController(self._cntrl)

        if parent:
            parent.cntrl = self._cntrl
        else:
            self.cntrl = self._cntrl

    def getAllControllers(self):
        return [self._cntrl]

    def getNetworkSideControllers(self):
        return [self._cntrl]

    def getMemRange(self, mem_ctrl):
        # TODO need some kind of transparent API for
        # MemCtrl+DRAM vs SimpleMemory
        if hasattr(mem_ctrl, "range"):
            return mem_ctrl.range
        else:
            return mem_ctrl.dram.range


class CHI_SNF_BootMem(CHI_SNF_Base):
    """
    Create the SNF for the boot memory
    """

    def __init__(self, ruby_system, parent, bootmem):
        super().__init__(ruby_system, parent)
        self._cntrl.memory_out_port = bootmem.port
        self._cntrl.addr_ranges = self.getMemRange(bootmem)


class CHI_SNF_MainMem(CHI_SNF_Base):
    """
    Create the SNF for a list main memory controllers
    """

    def __init__(self, ruby_system, parent, mem_ctrl=None):
        super().__init__(ruby_system, parent)
        if mem_ctrl:
            self._cntrl.memory_out_port = mem_ctrl.port
            self._cntrl.addr_ranges = self.getMemRange(mem_ctrl)
        # else bind ports and range later


class CHI_RNI_Base(CHI_Node):
    """
    Request node without cache / DMA
    """

    # The CHI controller can be a child of this object or another if
    # 'parent' if specified
    def __init__(self, ruby_system, parent):
        super().__init__(ruby_system)

        self._sequencer = RubySequencer(
            version=Versions.getSeqId(),
            ruby_system=ruby_system,
            clk_domain=ruby_system.clk_domain,
        )
        self._cntrl = CHI_DMAController(ruby_system, self._sequencer)

        if parent:
            parent.cntrl = self._cntrl
        else:
            self.cntrl = self._cntrl

        self.connectController(self._cntrl)

    def getAllControllers(self):
        return [self._cntrl]

    def getNetworkSideControllers(self):
        return [self._cntrl]


class CHI_RNI_DMA(CHI_RNI_Base):
    """
    DMA controller wiredup to a given dma port
    """

    def __init__(self, ruby_system, dma_port, parent):
        super().__init__(ruby_system, parent)
        assert dma_port != None
        self._sequencer.in_ports = dma_port


class CHI_RNI_IO(CHI_RNI_Base):
    """
    DMA controller wiredup to ruby_system IO port
    """

    def __init__(self, ruby_system, parent):
        super().__init__(ruby_system, parent)
        ruby_system._io_port = self._sequencer
