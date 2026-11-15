# Wishbone registered feedback bursts

See [Wishbone](wishbone.md) for classic cycles, options and signal names.

## Registered feedback bursts

Both roles accept optional `burst_tags: true` in classic mode. Omission or
`false` omits CTI and BTE and uses the classic transfer rules. Other protocols
reject this field, including explicit `false`. Tags with `cycles: pipelined`
produce `NCL_WISHBONE_OPTION`.
A tagged target also rejects its own `timeout` with this code.
See [wishbone_registered_feedback.yaml][burst-example] for a complete
definition.

| Interface | Behavior with tags |
| --- | --- |
| Initiator | The port accepts every CTI and BTE value and ignores it. Each accepted word is a classic transfer and one network request at its supplied address. RULE 4.10 covers CTI 001 and reserved values |
| Target INCR | At least two consecutive full words form a linear burst. CTI is 010 before the last word and 111 on the last word. BTE is 00 |
| Target WRAP | Complete physical WRAP4, WRAP8 and WRAP16 with full SEL use BTE 01, 10 and 11. Nonfinal transfers have CTI 010. The final data transfer has CTI 111 |
| Target FIXED | With `fixed_bursts: single`, at least two 32-bit physical transfers with constant nonzero SEL use CTI 001 and a final 111. BTE is 00 |
| Other target shapes | Classic CTI 000 and BTE 00. A full-word INCR prefix can form a burst. Its remaining partial words stay classic. Zero-SEL write words make no bus access |

Burst tags apply after packet splitting and width conversion. Packets carry
at most 128 bytes. Narrow INCR and split WRAP packets also hold at most 32
physical words.

The target buffers complete write packets in two banks of 32 physical words.
The active write packet holds one bank until its result is stored. The other
bank can receive the next packet while the bus serves the active packet.
Reads do not use a write bank. The bus serves packets in arrival order,
one packet at a time.

Within a tagged burst, data and read response space allow the target to keep
STB high and complete one word per clock edge. A resource wait between words
lowers STB and keeps CYC high. A cycle with CYC and STB low separates bursts,
classic transfers and packets. Until a word terminates, the target holds
address, data, SEL, WE, CTI and BTE stable and keeps STB high. The target does
not accept a termination while STB is low.

ERR and enabled RTY end only the current word. Later words continue. Each tagged
burst ends with a data transfer with CTI 111. Failed reads return zero. Writes
merge the errors into one packet response and do not roll back completed writes.

RTY does not retry. Without a response from the slave, the transfer can wait
indefinitely.

The following example shows a three-word read burst. Signals are the values
before each rising edge. The network returns read response space at edge C.
The slave keeps ACK high in the gap, as permitted by RULE 4.15.

| Edge | CYC | STB | CTI | BTE | ACK | Result |
| --- | --- | --- | --- | --- | --- | --- |
| A | 1 | 1 | 010 | 00 | 1 | First word completes |
| B | 1 | 1 | 010 | 00 | 1 | Second word completes, read response slots become full |
| C | 1 | 0 | 010 | 00 | 1 | No bus transfer, a read response leaves |
| D | 1 | 1 | 111 | 00 | 1 | Third word completes |
| E | 0 | 0 | 111 | 00 | 1 | Boundary cycle, no bus transfer |

A slow slave keeps the current word active until ACK, ERR or enabled RTY.
When no read response slot is free, the target pauses between words.
Write packet collection can overlap the preceding packet, but a write packet
starts only after its last physical word has entered a bank.

[burst-example]: ../examples/wishbone_registered_feedback.yaml
