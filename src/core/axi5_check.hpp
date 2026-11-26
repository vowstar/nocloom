#pragma once

namespace nocloom::detail {
class Builder;
struct ExchangeHardware;
void add_axi5_interface_checks(Builder &b, ExchangeHardware &hardware);
} // namespace nocloom::detail
