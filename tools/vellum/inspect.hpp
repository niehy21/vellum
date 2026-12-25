#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../../src/common/files.hpp"
#include "../common/console.hpp"
#include "../common/diagnostics.hpp"
#include "vellum/core/json.hpp"
#include "vellum/doc/checker.hpp"
#include "vellum/doc/document.hpp"
#include "vellum/doc/json_codec.hpp"
#include "vellum/doc/linearize.hpp"
#include "vellum/i18n/i18n.hpp"

namespace vellum::cli {

using files::native_path;
using files::read_file_bytes;
using files::utf8;

template <typename Run>
int run_cli(int argc, std::filesystem::path::value_type** argv, Run run,
            const i18n::Translator& tr = i18n::Translator{}) {
  try {
    std::vector<std::string> storage;
    for (int i = 1; i < argc; ++i) {
      storage.push_back(utf8(argv[i]));
    }
    const std::vector<std::string_view> args(storage.begin(), storage.end());
    return run(args);
  } catch (const std::filesystem::filesystem_error& error) {
    print_message(std::cerr, tr.tr_fmt("cli.file_error", {error.what()}) + '\n');
    return 1;
  }
}

inline Result<doc::Document> open_pdf(const std::string& path, ParseOptions options) {
  auto bytes = read_file_bytes(path);
  if (!bytes) {
    return bytes.error();
  }
  return doc::Document::open_copy(std::move(bytes.value()), std::move(options));
}

inline void print_xref(const doc::XRefTable& table) {
  std::vector<std::uint32_t> numbers;
  numbers.reserve(table.entries.size());
  for (const auto& entry : table.entries) {
    numbers.push_back(entry.first);
  }
  std::ranges::sort(numbers);

  std::cout << std::boolalpha << "{\n  \"used_recovery_scan\": " << table.used_recovery_scan
            << ",\n  \"has_xref_streams\": " << table.has_xref_streams
            << ",\n  \"xref_offsets\": [";
  for (std::size_t i = 0; i < table.xref_offsets.size(); ++i) {
    std::cout << (i == 0 ? "" : ", ") << table.xref_offsets[i];
  }
  std::cout << "],\n  \"entries\": [";
  for (const auto number : numbers) {
    const auto& entry = table.entries.at(number);
    std::cout << (number == numbers.front() ? "" : ",") << "\n    {\"object\": " << number;
    switch (entry.type) {
      case doc::XRefEntryType::Free:
        std::cout << ", \"type\": \"free\", \"next_free\": " << entry.field1
                  << ", \"generation\": " << entry.field2;
        break;
      case doc::XRefEntryType::InUse:
        std::cout << ", \"type\": \"in_use\", \"offset\": " << entry.field1
                  << ", \"generation\": " << entry.field2;
        break;
      case doc::XRefEntryType::Compressed:
        std::cout << ", \"type\": \"compressed\", \"object_stream\": " << entry.field1
                  << ", \"index\": " << entry.field2;
        break;
    }
    std::cout << "}";
  }
  std::cout << "\n  ]\n}\n";
}

inline int report_error(const Error& error, const i18n::Translator& tr = i18n::Translator{}) {
  print_message(std::cerr,
                tr.tr_fmt("cli.error", {error_code_name(error.code), std::to_string(error.offset),
                                        diagnostic_text(tr, error.message)}) +
                    '\n');
  return 1;
}

inline int report_checks(bool passed, const std::vector<doc::CheckIssue>& issues,
                         const i18n::Translator& tr) {
  for (const auto& issue : issues) {
    const bool error = issue.severity == doc::CheckIssue::Severity::Error;
    const auto severity = tr.tr(error ? "cli.issue.error" : "cli.issue.warning");
    const auto code = error_code_name(issue.code);
    const auto detail = diagnostic_text(tr, issue.message);
    const auto summary = issue.ref ? tr.tr_fmt("cli.object_issue",
                                               {severity, code, std::to_string(issue.ref->obj_num),
                                                std::to_string(issue.ref->gen_num), detail})
                                   : tr.tr_fmt("cli.issue", {severity, code, detail});
    print_message(std::cerr, summary + '\n');
  }
  return passed ? 0 : 1;
}

inline int inspect_document(const doc::Document& doc, std::string_view mode,
                            std::uint32_t number = 0,
                            const i18n::Translator& tr = i18n::Translator{}) {
  if (mode == "--check") {
    const auto report = doc::Checker::check(doc);
    const auto& stats = report.stats;
    std::cout << std::boolalpha << "{\n  \"ok\": " << report.ok()
              << ",\n  \"object_count\": " << stats.object_count
              << ",\n  \"stream_count\": " << stats.stream_count
              << ",\n  \"page_count\": " << stats.page_count
              << ",\n  \"used_recovery_scan\": " << stats.used_recovery_scan
              << ",\n  \"is_encrypted\": " << stats.is_encrypted
              << ",\n  \"is_linearized\": " << stats.is_linearized << "\n}\n";
    return report_checks(report.ok(), report.issues, tr);
  }
  if (mode == "--check-linearization") {
    const auto report = doc::Linearizer::inspect(doc);
    const auto& info = report.info;
    std::cout << std::boolalpha << "{\n  \"valid\": " << report.valid()
              << ",\n  \"is_linearized\": " << info.is_linearized
              << ",\n  \"file_length\": " << info.file_length
              << ",\n  \"hint_offset\": " << info.hint_offset
              << ",\n  \"hint_length\": " << info.hint_length
              << ",\n  \"first_page_obj\": " << info.first_page_obj
              << ",\n  \"first_page_end\": " << info.first_page_end
              << ",\n  \"page_count\": " << info.page_count
              << ",\n  \"main_xref_offset\": " << info.main_xref_offset
              << ",\n  \"first_page_number\": "
              << (info.first_page_number ? std::to_string(*info.first_page_number) : "null")
              << "\n}\n";
    return report_checks(report.valid(), report.issues, tr);
  }
  if (mode == "--show-encryption") {
    auto json = core::write_json(doc::encryption_info_json(doc.encryption_info()), 2);
    if (!json) {
      return report_error(json.error(), tr);
    }
    std::cout << json.value() << '\n';
  } else if (mode == "--show-xref") {
    print_xref(doc.xref());
  } else if (mode == "--dump-trailer") {
    std::cout << cos::CosObject::make_dict(doc.trailer()).to_json(2) << "\n";
  } else {
    cos::CosRef ref{number, 0};
    const auto& entries = doc.xref().entries;
    if (auto it = entries.find(number);
        it != entries.end() && it->second.type == doc::XRefEntryType::InUse) {
      if (it->second.field2 > std::numeric_limits<std::uint16_t>::max()) {
        print_message(std::cerr,
                      tr.tr_fmt("cli.invalid_generation", {std::to_string(number)}) + '\n');
        return 1;
      }
      ref.gen_num = static_cast<std::uint16_t>(it->second.field2);
    }
    auto object = doc.resolve_object(ref);
    if (!object) {
      return report_error(object.error(), tr);
    }
    std::cout << object.value().to_json(2) << "\n";
  }
  for (const auto& warning : doc.diagnostics()) {
    print_message(std::cerr, tr.tr_fmt("cli.warning", {std::to_string(warning.offset),
                                                       diagnostic_text(tr, warning.message)}) +
                                 '\n');
  }
  return 0;
}

}  // namespace vellum::cli
