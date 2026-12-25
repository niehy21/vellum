#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <future>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ui_text.hpp"
#include "vellum/doc/acroform.hpp"
#include "vellum/doc/attachments.hpp"
#include "vellum/doc/linearize.hpp"
#include "vellum/doc/signature.hpp"
#include "vellum/doc/structure_tree.hpp"

namespace vellum::studio {

class StudioController;
class Editor;

class Inspector {
public:
  enum class Tab { Current, Search, Edit, Document, Forms, Tags };
  static std::string pdf_date_now();
  void set_query(std::string_view query) {
    query_ = query;
    refresh_search_ = true;
  }
  void draw(StudioController& controller, Tab select, Editor& editor, Status& status,
            const UiText& ui);
  bool has_drafts() const { return !edits_.empty() || metadata_dirty_ || xmp_dirty_ || tag_dirty_; }
  bool sign_requested = false;
  bool verifying() const { return verification_.valid(); }
  Result<void> load_trust_anchors(const std::string& path);

private:
  void tags(StudioController& controller, Status& status, const UiText& ui);
  std::optional<Result<doc::StructureTree>> structure_;
  std::size_t selected_node_ = 0;
  std::string language_, alt_;
  bool tag_dirty_ = false;
  std::vector<int> depths_;
  std::map<cos::CosRef, std::size_t> page_indices_;
  void search(StudioController& controller, Status& status, const UiText& ui);
  void forms(StudioController& controller, Status& status, const UiText& ui);
  void document(StudioController& controller, Status& status, const UiText& ui);
  void signatures(StudioController& controller, Status& status, const UiText& ui);
  void metadata(StudioController& controller, Status& status, const UiText& ui);
  void xmp(StudioController& controller, Status& status, const UiText& ui);
  void objects(StudioController& controller, Status& status, const UiText& ui);

  // Cache errors too, so a broken document doesn't trigger a retry every frame.
  std::uint64_t revision_ = 0;
  std::string query_;
  bool case_sensitive_ = false;
  bool focus_search_ = false;
  bool refresh_search_ = false;

  std::optional<Result<std::vector<doc::FormFieldInfo>>> fields_;
  std::map<std::string, std::string> edits_;
  std::optional<Result<doc::DocumentMetadata>> metadata_;
  bool metadata_dirty_ = false;
  std::optional<Result<std::string>> xmp_;
  std::optional<bool> sync_xmp_;
  bool xmp_dirty_ = false;
  std::optional<Result<doc::CheckReport>> check_;
  std::optional<Result<doc::LinearizationReport>> linearization_;
  bool show_linearization_ = false;
  using Verification = Result<std::vector<doc::SignatureInfo>>;
  std::optional<Verification> signatures_;
  std::future<Verification> verification_;
  std::uint64_t verifying_revision_ = 0;
  std::size_t selected_signature_ = 0;
  doc::VerifyOptions verify_options_;
  std::string anchor_path_, anchor_entry_;

  std::uint32_t object_ = 1;
  std::optional<Result<std::string>> object_json_;
  std::size_t object_chunk_ = 0;
  std::size_t compressed_ = 0;
  std::size_t free_ = 0;
};

class SaveOptions {
public:
  bool draw(bool require_full_rewrite, const UiText& ui);
  [[nodiscard]] doc::WriteOptions options() const;
  [[nodiscard]] bool incremental() const { return incremental_; }
  void clear_passwords();
  ~SaveOptions() { clear_passwords(); }

private:
  int format_ = 0;
  int compression_ = 0;
  int security_ = 0;
  bool incremental_ = false;
  std::array<char, 128> user_{};
  std::array<char, 128> owner_{};
};

}  // namespace vellum::studio
