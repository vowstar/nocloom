# Mesh topology helper

`mesh_topology` creates explicit request and response graphs with fixed routes.
See [generate_mesh.cpp](../examples/generate_mesh.cpp) and its generated
[mesh_axi.yaml](../examples/mesh_axi.yaml).

With examples enabled, run `build/nocloom_mesh_example build/mesh-output` from
the repository root. The output directory must be new. It contains the ordinary
artifacts and `mesh_axi.yaml`. The example uses a 3 by 3 grid, four AXI4
initiators at the corners and one AXI4 target at every cell. With
`--order yx,xy` before the directory, it writes
[mesh_axi_yx.yaml](../examples/mesh_axi_yx.yaml) with Y-then-X requests.

```cpp
#include <nocloom/topology.hpp>

const auto topology = nocloom::mesh_topology(
    3, 3, {{"cpu", 0, 0}}, {{"memory", 2, 2}},
    nocloom::Connectivity{.all = true}, "main");
if (topology)
  definition.topology = topology.value();
```

Pass the same connectivity matrix to the helper and `Definition::connectivity`.
The helper returns `Result<ExchangeTopology>`. Failed results contain
diagnostics without a topology. It does no file I/O and prints nothing.

| Parameter | Values and default |
| --- | --- |
| `rows`, `columns` | Nonzero counts with a product from 1 to 128, including cells that carry no route |
| `initiators`, `targets` | Each list has 1 to 256 `MeshEndpoint` attachments, unique by name within its role |
| `MeshEndpoint::name` | A valid endpoint name that matches the complete definition |
| `MeshEndpoint::row`, `column` | Zero-based coordinates within the grid, each defaults to 0 |
| `MeshEndpoint::flows` | 1 to 32, default 1. For an initiator, use its `route_classes` count, or 1 without classes. For a target, use its `flows` count |
| `connectivity` | Required. `all` or admitted pairs with optional `source_path` and `target_path`, as in [connectivity](network.md#connectivity). Every attached endpoint must occur in a pair |
| `clock_domain` | Optional common node domain, absent by default. Copied to every retained node |
| `orders` | `MeshOrders` with `request` and `response`, each `MeshOrder::XThenY` (default) or `MeshOrder::YThenX` |

Columns are X and rows are Y. Node names are `mesh_r<row>_c<column>`, local to
each graph. A same-cell route contains one node and no link. Each admitted
route class and target flow pair has one route.

| Order | Hops | Route from `mesh_r0_c0` to `mesh_r2_c2` |
| --- | --- | --- |
| `XThenY` | Along X to the end column, then along Y | `mesh_r0_c0`, `mesh_r0_c1`, `mesh_r0_c2`, `mesh_r1_c2`, `mesh_r2_c2` |
| `YThenX` | Along Y to the end row, then along X | `mesh_r0_c0`, `mesh_r1_c0`, `mesh_r2_c0`, `mesh_r2_c1`, `mesh_r2_c2` |

Request routes start at the initiator cell and take `orders.request`. Response
routes start at the target cell and take `orders.response`. A response uses
the links of its request in reverse when the orders differ or the route does
not turn. Routes depend only on coordinates and orders, not on traffic. One
order per graph closes no route wait cycle. Both orders in one graph can close
one, and validation then fails with `NCL_SWITCH_ROUTE_CYCLE`.

Each graph retains only nodes and directed links used by its routes. Links join
adjacent cells. Both link directions are present when routes use both. Endpoint
and connectivity list order do not affect the topology or artifact content.
Node names, links, attachments and route keys are sorted. Widths, arbitration
and pipes keep their ordinary defaults.

The helper checks dimensions, attachments and connectivity. Set
`MeshEndpoint::flows` to match the endpoint declarations. Validate the complete
definition to check routes, endpoint identities, clock domains, mappings,
protocols and resource limits. The helper creates no additional hardware type.
