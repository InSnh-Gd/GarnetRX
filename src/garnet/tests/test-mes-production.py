#!/usr/bin/env python3
"""Extract the production MES startup, submission and queue ownership code."""
from pathlib import Path
import sys

source = Path(sys.argv[2]).read_text()
reg_begin = source.index("inline uint32_t mes_reg(")
reg_end = source.index("\n}\n", reg_begin) + 3
en_begin = source.index("kern_return_t mes_enable(")
en_end = source.index("\nkern_return_t mes_kiq_setting(", en_begin)
begin = source.index("    MESSetHwResourcesInput in{};", source.index("mes_init_full(DeviceContext"))
end = source.index("    for (uint32_t i = 0; i < kMES_PriorityLevels;", begin)


def cut(start, stop):
    first = source.index(start)
    return source[first:source.index(stop, first)] + "\n"


submit = (cut("volatile uint32_t gMesFenceSeq", "inline uint32_t mes_reg(") +
          cut("uint32_t mes_ring_write(", "} // namespace\n") +
          cut("bool mes_timeout_seen()", "\nkern_return_t mes_") +
          cut("kern_return_t mes_submit_pkt(", "\nkern_return_t mes_query_sched_status("))
init_begin = source.index("kern_return_t mes_init_full(DeviceContext")
init_end = source.index("\n}\n", init_begin) + 3
Path(sys.argv[1]).write_text(
    source[reg_begin:reg_end] + "\n" +
    source[en_begin:en_end] + "\n" +
    submit + source[init_begin:init_end] + "\n" +
    "MESSetHwResourcesInput queue_resources() {\n" + source[begin:end] +
    "    return in;\n}\n")
