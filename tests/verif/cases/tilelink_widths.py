"""TileLink endpoints with unequal words and both network widths."""

CASE = dict(
    contracts=["TL.ACCESS"],
    faults=[
        dict(id="read_data", contract="TL.ACCESS", expect=["SOURCE_R_DATA"],
             port="nl_i_s_d_data", corruption="^ 64'h0100000000000000"),
        dict(id="mask", contract="TL.ACCESS", expect=["TL.4.5.MASK"],
             port="nl_t_t_a_mask", corruption="& 8'h7f"),
    ],
)


def config(protocols, network, source, target, capacity, maximum, far=False):
    def options(protocol):
        return dict(max_transfer_bytes=maximum, size_width=4) if protocol == "tl_uh" else {}
    domains = ["main", "far"] if far else ["main"]
    cfg = dict(schema_version=10, name="tl_widths", address_width=32,
               reset_ports=[dict(name="reset_n")], test_ports=[dict(name="test")],
               clock_domains=[dict(name=d, clock_port="clk_" + d, reset_port="reset_n",
                                   test_port="test") for d in domains],
               initiators=[dict(name="s", clock_domain="main", protocol=protocols[0],
                                data_width=source, source_width=3, max_outstanding=4,
                                **options(protocols[0]))],
               targets=[dict(name="t", clock_domain=domains[-1], protocol=protocols[1],
                             data_width=target, source_width=2, max_outstanding=capacity,
                             mappings=[dict(base="0x1000", size="0x1000")],
                             **options(protocols[1]))],
               connectivity="all", transport=dict(data_width=network),
               output=dict(backend="verilog", language="verilog_2001"))
    if far:
        # The target in its own clock domain: requests switch beside the source, responses
        # beside the target.
        def plane(node, domain, entry, exit):
            return dict(nodes=[dict(name=node, clock_domain=domain)], links=[],
                        entries=[dict(endpoint=entry, node=node)],
                        exits=[dict(endpoint=exit, node=node)])
        cfg["topology"] = dict(request=plane("q", "main", "s", "t"),
                               response=plane("r", "far", "t", "s"))
    return cfg
