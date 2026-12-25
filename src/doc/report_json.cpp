#include <cstdint>
#include <utility>

#include "vellum/doc/json_codec.hpp"
#include "vellum/doc/linearize.hpp"
#include "vellum/doc/pdfa.hpp"
#include "vellum/doc/signature.hpp"

namespace vellum::doc {
namespace {

using core::JsonValue;
using Object = JsonValue::Object;

JsonValue issues_json(const std::vector<CheckIssue>& issues) {
  JsonValue::Array result;
  for (const auto& issue : issues) {
    JsonValue ref;
    if (issue.ref && issue.ref->obj_num) {
      ref =
          Object{{"$ref", JsonValue::Array{std::int64_t{issue.ref->obj_num}, issue.ref->gen_num}}};
    }
    const auto error = issue.severity == CheckIssue::Severity::Error;
    result.emplace_back(Object{{"severity", error ? "error" : "warning"},
                               {"code", error_code_name(issue.code)},
                               {"ref", std::move(ref)},
                               {"message", issue.message}});
  }
  return result;
}

}  // namespace

core::JsonValue report_json(const CheckReport& report) {
  const auto& s = report.stats;
  return Object{{"ok", report.ok()},
                {"object_count", static_cast<std::int64_t>(s.object_count)},
                {"stream_count", static_cast<std::int64_t>(s.stream_count)},
                {"page_count", static_cast<std::int64_t>(s.page_count)},
                {"used_recovery_scan", s.used_recovery_scan},
                {"is_encrypted", s.is_encrypted},
                {"is_linearized", s.is_linearized},
                {"issues", issues_json(report.issues)}};
}

core::JsonValue report_json(const LinearizationReport& report) {
  const auto& i = report.info;
  JsonValue page;
  if (i.first_page_number) {
    page = std::int64_t{*i.first_page_number};
  }
  return Object{{"valid", report.valid()},
                {"is_linearized", i.is_linearized},
                {"file_length", static_cast<std::int64_t>(i.file_length)},
                {"hint_offset", static_cast<std::int64_t>(i.hint_offset)},
                {"hint_length", static_cast<std::int64_t>(i.hint_length)},
                {"first_page_obj", std::int64_t{i.first_page_obj}},
                {"first_page_end", static_cast<std::int64_t>(i.first_page_end)},
                {"page_count", std::int64_t{i.page_count}},
                {"main_xref_offset", static_cast<std::int64_t>(i.main_xref_offset)},
                {"first_page_number", page},
                {"issues", issues_json(report.issues)}};
}

core::JsonValue report_json(const PdfAReport& report) {
  return Object{{"level", report.level == PdfALevel::PdfA_1b ? "1b" : "2b"},
                {"compliant", report.compliant},
                {"issues", issues_json(report.issues)}};
}

Result<std::string> signatures_json(const Document& doc) {
  return signatures_json(doc, {});
}

Result<std::string> signatures_json(const Document& doc, const VerifyOptions& options) {
  auto signatures = SignatureVerifier::verify_all(doc, options);
  if (!signatures) {
    return signatures.error();
  }
  JsonValue::Array result;
  for (const auto& sig : signatures.value()) {
    JsonValue cert;
    if (sig.certificate) {
      const auto& c = *sig.certificate;
      cert = JsonValue::Object{
          {"subject_cn", c.subject_cn}, {"issuer_cn", c.issuer_cn},
          {"serial_hex", c.serial_hex}, {"not_before", c.not_before},
          {"not_after", c.not_after},   {"key_bits", static_cast<std::int64_t>(c.key_bits)}};
    }
    JsonValue::Array range;
    for (const auto number : sig.byte_range) {
      range.emplace_back(static_cast<std::int64_t>(number));
    }
    result.emplace_back(
        JsonValue::Object{{"field_name", sig.field_name},
                          {"filter", sig.filter},
                          {"sub_filter", sig.sub_filter},
                          {"signer_name", sig.signer_name},
                          {"signing_time", sig.signing_time},
                          {"reason", sig.reason},
                          {"location", sig.location},
                          {"byte_range", std::move(range)},
                          {"covers_whole_document", sig.covers_whole_document},
                          {"byte_range_valid", sig.byte_range_valid},
                          {"digest_valid", sig.digest_valid},
                          {"signature_valid", sig.signature_valid},
                          {"algorithm", sig.algorithm},
                          {"document_unmodified",
                           sig.covers_whole_document && sig.digest_valid && sig.signature_valid},
                          {"chain_valid", sig.chain_valid},
                          {"trusted", sig.trusted},
                          {"trust_message", sig.trust_message},
                          {"timestamp_present", sig.timestamp_present},
                          {"timestamp_valid", sig.timestamp_valid},
                          {"timestamp_trusted", sig.timestamp_trusted},
                          {"timestamp_time", sig.timestamp_time},
                          {"tsa_name", sig.tsa_name},
                          {"certificate", std::move(cert)},
                          {"issues", JsonValue::Array(sig.issues.begin(), sig.issues.end())}});
  }
  return core::write_json(JsonValue::Object{{"signatures", std::move(result)}}, 2, doc.limits());
}

}  // namespace vellum::doc
