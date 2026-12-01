# AXI5 interface checks

Set `axi5.interface_check` independently on each AXI5 or ACE5-Lite endpoint.
This field sets Check_Type from the AXI specification, Issue L, section A16.2.

| Value | Check_Type | Ports |
| --- | --- | --- |
| `none` | False | No check signals or error output |
| `data` | Odd_Parity_Byte_Data | WDATACHK and RDATACHK for the channels present |
| `all` | Odd_Parity_Byte_All | The check groups below for the channels and signals present |

For example, set `axi5: {interface_check: all}` on an initiator and on the
target if both interfaces use all-signal parity. Check ports use the same
prefix as the corresponding AXI signals. A check signal follows the direction
of the signal it covers.

## Check groups

The check bit makes the number of ones in its group odd. A byte group uses
one bit per eight bits, starting at the least significant end. The last group
can be shorter. A fixed group uses one check bit for all its fields.

| Channel | Byte groups | Fixed groups |
| --- | --- | --- |
| AW, AR | AxIDCHK covers AxID in the low bits and AxIDUNQ above it. AxADDRCHK, AxUSERCHK, AxLOOPCHK, AxMMUSIDCHK and AxMMUSSIDCHK each cover their matching signal | AxCTLCHK0 (AxSIZE, AxBURST, AxLOCK, AxPROT), AxCTLCHK1 (AxREGION, AxCACHE, AxQOS), AxCTLCHK2 (AxDOMAIN, AxSNOOP), AxCTLCHK3 (AWATOP, AWCMO on AW, AxTAGOP), AxINSTPRIVCHK (AxINST, AxPRIV), AxMMUCHK (AxMMUATST, AxMMUFLOW, AxMMUSECSID, AxMMUSSIDV, AxMMUVALID, with implicit AxMMUVALID 1 on `v1` and `v2`), and single-signal checks for AxLEN, AxPAS, AxTRACE, AxPBHA, AxNSAID, AxMPAM and AxSUBSYSID |
| AW only | | AWSTASHNIDCHK (AWSTASHNID, AWSTASHNIDEN) and AWSTASHLPIDCHK (AWSTASHLPID, AWSTASHLPIDEN) |
| W | WDATACHK, WSTRBCHK, WUSERCHK and WPOISONCHK. WTAGCHK has one bit per 16-byte granule covering WTAG nibble and WTAGUPDATE bit | WLASTCHK and WTRACECHK |
| B | BIDCHK covers BID in the low bits and BIDUNQ above it. BUSERCHK and BLOOPCHK each cover their matching signal | BRESPCHK covers BRESP, BCOMP, BPERSIST and BTAGMATCH, using the implicit BCOMP value of 1 when BCOMP is absent. BTRACECHK covers BTRACE |
| R | RIDCHK covers RID in the low bits and RIDUNQ above it. RDATACHK, RUSERCHK, RPOISONCHK and RLOOPCHK each cover their matching signal. RTAGCHK has one bit per 16-byte granule covering RTAG nibble | RRESPCHK, RLASTCHK and RTRACECHK |
| Every present channel | | VALIDCHK and READYCHK are the complements of VALID and READY |

An absent optional field contributes its specified default parity to a shared
group. If all fields in the group are absent, the port omits the check signal.
Connect a peer whose physical signals and parity groups agree with the port.
For example, an output field that has no input at its peer can prevent
reliable checking of a shared group.

## Timing and errors

The network checks incoming payload while VALID is high, including stalls and
inactive data byte lanes. It checks incoming VALID and READY on every port
clock edge while the port reset is released. Outgoing check bits are computed
from the values driven on the physical port after any endpoint pipes, width
conversion, packet splitting or clock domain crossing.

An enabled endpoint has a five-bit output named `nl_i_<name>_check_error` or
`nl_t_<name>_check_error`. Bits 0 to 4 report AW, W, B, AR and R, respectively.
A set bit after the sampling edge reports an error observed at that edge.

An errored payload beat reports once even if it stalls. A second, different
error on the same stalled beat does not report again. A continuous mismatch
on an incoming VALID or READY reports once. Errors that occur on the same
channel at the same edge share one report. Consecutive reports can keep a bit
high on successive edges. Reset clears the output.

The network continues its normal AXI logic using the received wires. An error
can change the transaction, including its address, data, response or handshake.
The network takes no action on an error. Use the error output to handle the
fault.

## Protection between ports

The check bits are local to each bus interface. When
[link parity](link-parity.md) is off, port checks give no parity coverage to
any internal bit between the input check and the output generator. This
includes addresses, data, strobes, IDs, attributes, responses, user fields
and internal handshakes. Link parity protects its own header and payload
groups when enabled.
