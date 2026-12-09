# Copyright (c) 2021 ARM Limited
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
CA/HA dual-chiplet 4×12 mesh NoC configuration.

Router layout (row-major numbering, 4 rows × 12 columns):

         Chiplet 0                          Chiplet 1
  col0  col1-4       col5  col6       col7-10      col11
  MEM   Core+LLC     D2D   D2D        Core+LLC     MEM
  ┌──────────────────┐    ┌──────────────────────────┐
  │  0  1  2  3  4  5│←→│ 6  7  8  9 10 11         │  row 0
  │ 12 13 14 15 16 17│←→│18 19 20 21 22 23         │  row 1
  │ 24 25 26 27 28 29│←→│30 31 32 33 34 35         │  row 2
  │ 36 37 38 39 40 41│←→│42 43 44 45 46 47         │  row 3
  └──────────────────┘    └──────────────────────────┘

Cross-chiplet D2D links: (5↔6), (17↔18), (29↔30), (41↔42)
  Latency: 100 cycles @ 2 GHz = 50 ns
"""

from ruby import CHI_config


CA_HA_SPLIT = True


MAIN_MEM_MIN = 0x200000000
MAIN_MEM_MAX = 0x600000000
BOOT_MEM_MIN = 0x0
BOOT_MEM_MAX = 0x4000000
MN_MIN = 0x0
MN_MAX = 0x400

NODE_ID_BASE = {
    "L1I": 0,
    "L1D": 32,
    "RNF": 64,
    "CA": 96,
    "HA": 160,
    "HNF": 160,   # alias for HA; routing_helper requires this key for HA ranges
    "SNF": 192,
    "BOOT_SNF": 200,
    "MN": 201,
    "RNI": 202,
}

OPTIONAL_ROUTE_NODE_IDS = (200,)

# Address allocation scheme:
#   CA: PA[9:6] (4 bits, 16-way interleave per chiplet, no die bit)
#   HA: PA[10]+PA[9:6] (5 bits, 32-way interleave across both dies)
#   SNF: PA[10]+PA[9:8] (3 bits, 8-way interleave)
CA_MASK = 0x3C0
HA_MASK = 0x7C0
SNF_MASK = 0x700

_DIE_BIT = 10
_CA_SHIFT = 6
_HA_SHIFT = 6
_SNF_SHIFT = 8

def CA_INTLV(slice):
    return (slice << _CA_SHIFT)

def HA_INTLV(die, slice):
    return (die << _DIE_BIT) | (slice << _HA_SHIFT)

def SNF_INTLV(die, slice):
    return (die << _DIE_BIT) | (slice << _SNF_SHIFT)

route_table = [
    ("MN",  MN_MIN,       MN_MAX,       0x0,     0x0,              201),
    ("SNF", BOOT_MEM_MIN, BOOT_MEM_MAX, 0x0,     0x0,              200),

    # CA: Die 0 (nodes 96-111), PA[9:6] selects slice
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV( 0),  96),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV( 1),  97),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV( 2),  98),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV( 3),  99),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV( 4), 100),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV( 5), 101),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV( 6), 102),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV( 7), 103),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV( 8), 104),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV( 9), 105),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV(10), 106),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV(11), 107),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV(12), 108),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV(13), 109),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV(14), 110),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV(15), 111),
    # CA: Die 1 (nodes 112-127), same PA[9:6] interleave, different node IDs
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV( 0), 112),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV( 1), 113),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV( 2), 114),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV( 3), 115),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV( 4), 116),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV( 5), 117),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV( 6), 118),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV( 7), 119),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV( 8), 120),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV( 9), 121),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV(10), 122),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV(11), 123),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV(12), 124),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV(13), 125),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV(14), 126),
    ("CA", MAIN_MEM_MIN, MAIN_MEM_MAX, CA_MASK, CA_INTLV(15), 127),

    # HA: Die 0 (nodes 160-175), PA[10]+PA[9:6]
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(0,  0), 160),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(0,  1), 161),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(0,  2), 162),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(0,  3), 163),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(0,  4), 164),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(0,  5), 165),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(0,  6), 166),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(0,  7), 167),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(0,  8), 168),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(0,  9), 169),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(0, 10), 170),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(0, 11), 171),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(0, 12), 172),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(0, 13), 173),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(0, 14), 174),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(0, 15), 175),
    # HA: Die 1 (nodes 176-191), PA[10]+PA[9:6]
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(1,  0), 176),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(1,  1), 177),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(1,  2), 178),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(1,  3), 179),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(1,  4), 180),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(1,  5), 181),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(1,  6), 182),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(1,  7), 183),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(1,  8), 184),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(1,  9), 185),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(1, 10), 186),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(1, 11), 187),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(1, 12), 188),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(1, 13), 189),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(1, 14), 190),
    ("HNF", MAIN_MEM_MIN, MAIN_MEM_MAX, HA_MASK, HA_INTLV(1, 15), 191),

    # SNF: Die 0 (nodes 192-195)
    ("SNF", MAIN_MEM_MIN, MAIN_MEM_MAX, SNF_MASK, SNF_INTLV(0, 0), 192),
    ("SNF", MAIN_MEM_MIN, MAIN_MEM_MAX, SNF_MASK, SNF_INTLV(0, 1), 193),
    ("SNF", MAIN_MEM_MIN, MAIN_MEM_MAX, SNF_MASK, SNF_INTLV(0, 2), 194),
    ("SNF", MAIN_MEM_MIN, MAIN_MEM_MAX, SNF_MASK, SNF_INTLV(0, 3), 195),
    # SNF: Die 1 (nodes 196-199)
    ("SNF", MAIN_MEM_MIN, MAIN_MEM_MAX, SNF_MASK, SNF_INTLV(1, 0), 196),
    ("SNF", MAIN_MEM_MIN, MAIN_MEM_MAX, SNF_MASK, SNF_INTLV(1, 1), 197),
    ("SNF", MAIN_MEM_MIN, MAIN_MEM_MAX, SNF_MASK, SNF_INTLV(1, 2), 198),
    ("SNF", MAIN_MEM_MIN, MAIN_MEM_MAX, SNF_MASK, SNF_INTLV(1, 3), 199),
]

class NoC_Params(CHI_config.NoC_Params):
    num_rows = 4
    num_cols = 12
    cross_links = [
        (5, 6), (6, 5),
        (17, 18), (18, 17),
        (29, 30), (30, 29),
        (41, 42), (42, 41),
    ]
    cross_link_latency = 100


_core_routers = [
    # Chiplet 0: col 1-4, rows 0-3
    1, 2, 3, 4,
    13, 14, 15, 16,
    25, 26, 27, 28,
    37, 38, 39, 40,
    # Chiplet 1: col 7-10, rows 0-3
    7, 8, 9, 10,
    19, 20, 21, 22,
    31, 32, 33, 34,
    43, 44, 45, 46,
]

_mem_routers = [
    0, 12, 24, 36,
    11, 23, 35, 47,
]


class CHI_RNF(CHI_config.CHI_RNF):
    """Cores distributed across col 1-4 and col 7-10 routers (round-robin)."""
    class NoC_Params(CHI_config.CHI_RNF.NoC_Params):
        router_list = _core_routers


class CHI_CA(CHI_config.CHI_CA):
    """CA slices distributed across col 1-4 and col 7-10 routers."""
    class NoC_Params(CHI_config.CHI_CA.NoC_Params):
        router_list = _core_routers
        num_nodes_per_router = 1


class CHI_HA(CHI_config.CHI_HA):
    """HA slices distributed across col 1-4 and col 7-10 routers."""
    class NoC_Params(CHI_config.CHI_HA.NoC_Params):
        router_list = _core_routers
        num_nodes_per_router = 1


# Backward-compatibility alias: CHI.py imports CHI_HNF from the chi_config
# module. In the CA/HA split topology the global home role is CHI_HA, so we
# expose it under the legacy name so CHI.py can still look it up and then
# detect the split via the separate CHI_CA attribute.
CHI_HNF = CHI_HA


class CHI_MN(CHI_config.CHI_MN):
    """Misc node on Chiplet 0, col 0, row 0."""
    class NoC_Params(CHI_config.CHI_MN.NoC_Params):
        router_list = [0]


class CHI_SNF_MainMem(CHI_config.CHI_SNF_MainMem):
    """8 DDR5 channels: 4 on col 0 (Chiplet 0), 4 on col 11 (Chiplet 1)."""
    class NoC_Params(CHI_config.CHI_SNF_MainMem.NoC_Params):
        router_list = _mem_routers


class CHI_SNF_BootMem(CHI_config.CHI_SNF_BootMem):
    """Boot memory on Chiplet 0, col 0, row 0."""
    class NoC_Params(CHI_config.CHI_SNF_BootMem.NoC_Params):
        router_list = [0]


class CHI_RNI_DMA(CHI_config.CHI_RNI_DMA):
    """DMA on Chiplet 0, col 0, row 0."""
    class NoC_Params(CHI_config.CHI_RNI_DMA.NoC_Params):
        router_list = [0]


class CHI_RNI_IO(CHI_config.CHI_RNI_IO):
    """IO on Chiplet 0, col 0, row 0."""
    class NoC_Params(CHI_config.CHI_RNI_IO.NoC_Params):
        router_list = [0]
