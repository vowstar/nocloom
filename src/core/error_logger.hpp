#pragma once
#include "component.hpp"
#include "register_bank.hpp"
#include <span>
#include <string>
#include <vector>

// Each target probe holds one failed packet's snapshot until delivery completes.
// Errors arriving while it is occupied are dropped, and the waiting record reports that loss to
// the first logger. Logging never blocks data responses.
// Same-domain probes deliver whole records. Crossed probes send fixed-width words,
// lowest bits first, and a separate last flag through a backpressured FIFO.
// The snapshot is released only when the final word enters the FIFO.
// The receiver assembles the prefix and captures on the final word handshake.
// Word data, last and snapshot remain stable while a word waits, except the drop flag in the
// last word: it can rise while that word waits and is taken with the word.
// Reset discards partial frames.
//
// Each logger keeps its first record until clear. A full slot drops later records and says so
// in its overflow bit, or makes them wait when wait_when_full is set. A record that arrives in the
// cycle of a clear is captured: the logger stays full, with the new record. The alarm follows valid
// and alarm enable one logger clock later. Filters select fields and error classes. A chain
// forwards rejected records, or every record with pass_all. A waiting chain affects only
// logging.
namespace nocloom::detail {
// A bit of a record's field and the value a filter wants of it.
struct RecordFilterBit {
  unsigned bit = 0;
  bool value = false;
  bool operator==(const RecordFilterBit &) const = default;
};
// A further logger of a chain: what ErrorLoggerPlan says of its first.
struct ChainedLogger {
  std::vector<unsigned> excluded_classes;
  std::vector<RecordFilterBit> user_filters, audit_filters;
  bool pass_all = false;
  bool operator==(const ChainedLogger &) const = default;
};
struct RecordLayout {
  struct Field {
    std::string name;
    unsigned width = 0, lsb = 0;
    bool operator==(const Field &) const = default;
  };
  std::vector<Field> fields;
  unsigned bits = 0;
  unsigned words(unsigned word_bits) const { return bits / word_bits + (bits % word_bits != 0); }
  bool operator==(const RecordLayout &) const = default;
};
struct ErrorLoggerPlan {
  std::string name;
  ErrorRecordShape shape;
  unsigned targets = 1;      // record sources
  unsigned serial_words = 1; // serial words of a record
  unsigned serial_word_bits = 32;
  // Error codes the logger drops as it takes them (they wait all the same).
  std::vector<unsigned> excluded_classes;
  // Flag values a record must have or the logger drops it as it takes it (it stalls all the same).
  std::vector<RecordFilterBit> user_filters, audit_filters;
  // The record leaves to the next logger though this one logs it.
  bool pass_all = false;
  // The loggers after this one, each with its bank's faces and its alarm.
  std::vector<ChainedLogger> chain;
  // Every packet's length field holds this one value (a network of APB words); zero: it varies.
  unsigned fixed_length = 0;
  // The targets are in another clock domain: faces word<k> in place of event<k>.
  bool crossed = false;
  bool operator==(const ErrorLoggerPlan &) const = default;
};
RecordLayout error_record_layout(const ErrorLoggerPlan &plan);
// Same-domain inputs event<k> carry moved, head, tail, failed and record fields.
// Crossed inputs word<k> carry valid, data and last with ready backpressure.
// Controls provide alarm_enable, wait_when_full, record_held_clear and record_overflow_clear.
// Outputs provide record fields and alarm. Chain slots use numeric suffixes.
// Related probes sample on the root clock, qualified by the target and log edges.
Result<NodeHardware> lower_error_logger(const ErrorLoggerPlan &plan,
                                        std::span<const unsigned> related_probes = {},
                                        bool selected_log_edges = false,
                                        bool decouple_payload = false);
inline unsigned error_record_word_bits(const ErrorLoggerPlan &plan) {
  return plan.serial_word_bits;
}
// Fields of one parity record crossing beat, in channel order.
std::vector<std::pair<std::string, unsigned>> parity_record_fields(const ErrorRecordShape &shape);
// Sender: event_* and word_ready inputs, word_valid, word_data and word_last outputs.
Result<NodeHardware> lower_error_sender(const ErrorLoggerPlan &plan, unsigned target,
                                        bool decouple_payload = false);
// The classes of an error, a bit each, in the order a request meets their checks. A network
// that tells no classes apart has none in its records.
enum ErrorClass : unsigned {
  ClassDecode = 1,
  ClassTarget = 2,
  ClassParity = 4,
  ClassTranslationFault = 8
};
inline constexpr unsigned error_class_bits = 2;
inline constexpr unsigned parity_class_bits = 3;
inline constexpr unsigned extended_error_class_bits = 4;
} // namespace nocloom::detail
