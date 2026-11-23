# IP-XACT output

`--ipxact` generates an IEEE 1685-2009 component file named
`nocloom_<name>.ipxact.xml`. See [output files](outputs.md) for the full output
set and bundle lists.

## Options and naming

`IpxactOptions` accepts vendor, library and version. Vendor and library default
to `nocloom`. Empty version uses `1.0`.

IP-XACT remap states reject conflicting input values or a `false` selector other
than one comparison of a one-bit input (`NCL_ADDRESS_CONDITION`).

The component names its elements after the definition:

| Element | Name |
| --- | --- |
| Bus interface | The endpoint name, or `<target>_<flow>` for each port set of an APB, AHB or AXI4-Lite target with several flows |
| Address space | `<target>_space`, or `<target>_<flow>_space` for a port set |
| Memory map | `<initiator>_map` for an initiator that reaches a target, and `<initiator>_map_<state>` for each remap |
| Remap state | The selectors of the condition in name order, joined by `_and_`, each with `not_` when it is `false` |

Two elements of one kind with the same name give `NCL_IPXACT_NAME`. Examples
are an initiator and a target of the same name, or a selector `high_and_rom`
next to a condition on `high` and `rom`. TileLink and Wishbone endpoints have no
bus interface. The check applies only when the IP-XACT component is requested.

## Integration

Each initiator is a subordinate interface with a memory map and opaque bridges
to connected target manager interfaces. Targets have address spaces, one segment
per distinct local interval, ending at the highest local segment. Initiator
memory maps contain reached global windows in 8-bit address units.

TileLink and Wishbone target windows use address blocks. A TileLink or Wishbone
initiator has a memory map and no interface. Each block records its global base,
range and width. The `targetSegment` element in the `urn:nocloom:ipxact`
namespace links the block to its target address space and local segment.

APB, AHB and AXI4-Lite targets with multiple flows have one bus interface per
flow, named with that flow suffix. AXI targets use one interface with flow in
the ID. The model has an RTL view and every top-level port. Clock drivers use
known input periods and half-period pulse widths in picoseconds. Both values
are rounded down to a femtosecond. Ports narrower than fixed AMBA logical
widths map to their low bits.

Endpoint clocks and resets map to protocol clock and active-low reset signals.

The component refers to Arm's public AMBA bus and matching RTL abstraction
definitions, which the integrator must obtain separately. Bus definitions use
the vendor `amba.com`. An abstraction has the bus name with the suffix `_rtl`.

| Protocol | Library | Bus name | Version |
| --- | --- | --- | --- |
| AXI5 | `AMBA5` | `AXI5` | `r0p0_0` |
| ACE5-Lite | `AMBA5` | `ACE5-Lite` | `r0p0_0` |
| APB5 | `AMBA5` | `APB5` | `r0p0_0` |
| AXI4 | `AMBA4` | `AXI4` | `r0p0_0` |
| AXI4-Lite | `AMBA4` | `AXI4-Lite` | `r0p0_0` |
| APB4 | `AMBA4` | `APB4` | `r0p0_0` |
| AXI3 | `AMBA3` | `AXI` | `r2p0_0` |
| APB3 | `AMBA3` | `APB` | `r2p0_0` |
| AHB-Lite, AHB5 | `AMBA3` | `AHBLite` | `r2p0_0` |
| APB2 | `AMBA2` | `APB` | `r2p0_4` |

Ports absent from an AMBA abstraction stay plain model ports. These include
target HSEL and the target `hready` output, two-bit HRESP, timeout status, test,
enable, ungate and address inputs. The AHB target `hreadyout` input maps to
logical HREADY on the master interface. Its `hready` output feeds slave HREADY
inputs as a plain model port. AHB initiator HSEL, HREADY and HREADYOUT map to
their subordinate abstraction signals. See
[AHB target ready connections](ahb.md#target-ready-connections).

The component has neither register descriptions nor file sets. Use the bundle
to select RTL source files.

`add_ipxact` requires artifacts generated from the same definition. It adds XML
and changes only the bundle list.
