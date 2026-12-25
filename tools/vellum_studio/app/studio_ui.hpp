#pragma once

#include <array>
#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "inspector.hpp"
#include "preferences.hpp"
#include "print.hpp"
#include "studio_controller.hpp"
#include "studio_render_worker.hpp"
#include "texture.hpp"
#include "ui_text.hpp"
#include "vellum/render/diff.hpp"
#include "viewport.hpp"

struct GLFWwindow;
struct ImFont;

namespace vellum::studio {

class WindowChrome;

class StudioUi {
public:
  StudioUi(GLFWwindow* window, WindowChrome* chrome, i18n::Locale locale, Preferences prefs = {});
  Preferences preferences() const;
  void open(const std::filesystem::path& path, std::string_view query = {});
  void request_close();
  std::size_t tab_count() const { return tabs_.size(); }
  std::size_t active_tab_index() const { return active_tab_; }
  void show_print();
  enum class StampTool { Watermark, HeaderFooter, Bates };
  void show_stamp(StampTool tool);
  void show_optimize();
  void show_exports();
  void show_ocr();
  void show_pdfa();
  void show_sign();
  bool show_comparison(const std::filesystem::path& path);
  void begin_crop(content::Rect rect = {});
  void show_settings() { popup_ = Popup::Settings; }
  void set_scale(float scale);
  void draw();

private:
  enum class Action {
    None,
    Open,
    Close,
    Exit,
    Merge,
    Split,
    SaveAs,
    Png,
    Svg,
    Json,
    FromMarkdown,
    FromHtml,
    Html,
    Docx,
    Xlsx,
    PdfA,
    AddAttachment,
    InsertImage,
    CustomStamp,
    ReplaceImage,
    Compare,
    SaveSigned,
    SaveOptimized,
    Extract
  };
  enum class Popup {
    None,
    Discard,
    Password,
    Path,
    Save,
    Merge,
    DeletePage,
    Apply,
    Overwrite,
    About,
    Settings,
    Print,
    ExternalLink,
    Watermark,
    HeaderFooter,
    Bates,
    Sign,
    Optimize,
    Compare,
    Images,
    Exports,
    Ocr,
    PdfA
  };

  struct DocumentTab {
    std::uint64_t id = 0;
    StudioController model;
    Viewport viewport;
    Inspector inspector;
    Editor editor;
    Status status;
    bool focus_search = false;
    bool focus_document = false;
    std::uint64_t revision = 0;
    bool linearized = false;
    PageInput page_input;
    std::optional<std::size_t> last_thumbnail;
    std::set<std::size_t> failed_thumbnails;
    std::optional<Result<std::vector<doc::OutlineItem>>> outlines;
    std::optional<Result<std::vector<doc::AttachmentInfo>>> attachments;
    std::optional<Result<std::vector<doc::LayerInfo>>> layers;
    bool dirty() const;
    void configure(const Preferences& prefs);
  };

  DocumentTab& tab() { return tabs_.empty() ? home_ : *tabs_[active_tab_]; }
  const DocumentTab& tab() const { return tabs_.empty() ? home_ : *tabs_[active_tab_]; }
  std::optional<std::size_t> find_tab(const std::filesystem::path& path) const;
  void activate_tab(std::size_t index);
  void close_tab();
  bool open_tab(bool retry = false);
  void tab_bar(float height);
  void layout_switcher(float side);
  void blank_page_menu();
  void theme();
  void menu();
  void set_locale(i18n::Locale locale);
  void settings_button(bool compact);
  void settings();
  void toolbar(bool single_row);
  void shortcuts();
  void sidebar(StudioRenderWorker::Frame& frame);
  void thumbnails(StudioRenderWorker::Frame& frame);
  void outline_tree(const std::vector<doc::OutlineItem>& items);
  void attachments();
  void layers();
  void tools_menu(bool enabled);
  void conversion_dialog(Popup popup);
  void create_pdf(StudioController::Input input, std::span<const std::filesystem::path> paths);
  std::vector<std::filesystem::path> images_;
  bool fit_images_ = true;
  std::future<Result<std::vector<content::OcrPageResult>>> ocr_job_;
  std::uint64_t ocr_tab_ = 0, ocr_revision_ = 0;
  std::vector<doc::CheckIssue> blockers_;
  void stamp_dialog(Popup id);
  void sign_dialog();
  void sign_identity();
  void sign_appearance();
  void sign_placement();
  void begin_signing();
  void optimize_dialog();
  void compare_dialog();
  void analyze_size();
  void compare_page();
  bool prepare_tool();
  void welcome();
  void recent_files(bool menu);
  void pick_banner();
  void status_bar(bool sidebar_visible);
  void page_controls(float field_width, const std::string& total);
  void modals();
  void choose(Action action);
  void accept_path(bool picker_confirms_overwrite);
  void dispatch();
  void confirm_close(Action action, std::optional<std::size_t> index = {});
  static bool writes_file(Action action);
  void save();
  void copy();
  void clear_password();
  bool report(const Result<void>& result, std::string_view success = {},
              std::string_view argument = {});

  GLFWwindow* window_;
  WindowChrome* chrome_ = nullptr;
  UiText ui_;
  ImFont* default_font_;
  ImFont* japanese_font_;
  DocumentTab home_;
  std::vector<std::unique_ptr<DocumentTab>> tabs_;
  std::size_t active_tab_ = 0;
  std::uint64_t next_id_ = 1;
  std::size_t first_tab_ = 0, closing_tab_ = 0;
  bool reveal_tab_ = false;
  PrintOptions print_;
  bool blank_after_ = true;
  TextureCache textures_;
  // Joined before GL textures, the window and GLFW are destroyed.
  std::optional<StudioRenderWorker> renderer_;
  Preferences prefs_;
  float scale_ = 1;
  std::string attachment_key_;

  struct StampSettings {
    doc::WatermarkOptions watermark;
    doc::HeaderFooterOptions header;
    doc::BatesOptions bates;
    std::string image_path, font_filter;
    bool use_image = false;
  } stamp_;
  struct Signing {
    struct Password {
      std::array<char, 512> text{};
      void clear();
      ~Password() { clear(); }
    } password;
    enum class Source { Pkcs12, Pem, Store };
    enum class Seal { Pad, Image, Text };
    Source source = Source::Pkcs12;
    Seal seal = Seal::Pad;
    std::string certificate, key, pfx, image, reason, location, field;
    std::vector<std::pair<std::string, std::string>> certificates;
    std::size_t selected = 0;
    bool pss = false, cades = true;
    doc::SignatureAppearance appearance;
    std::string font_filter;
    int digest = 0;
    std::array<float, 3> color{.08f, .23f, .56f};
    int page = 1;
    content::Rect rect;
    std::optional<content::Point> start;
    std::optional<std::size_t> preview_page;
    std::unique_ptr<GlTexture> page_texture;
    std::future<Result<std::vector<std::byte>>> job;
    std::vector<std::byte> output;
    std::uint64_t tab = 0, revision = 0;
  } sign_;
  struct Optimization {
    doc::OptimizeOptions options;
    std::future<Result<doc::OptimizeResult>> job;
    std::optional<doc::OptimizeResult> result;
    std::uint64_t tab = 0, revision = 0;
  } optimize_;
  struct Comparison {
    std::unique_ptr<StudioController> other;
    std::future<Result<render::PageDiff>> job;
    std::optional<render::PageDiff> result;
    std::array<std::unique_ptr<GlTexture>, 3> textures;
    std::vector<std::size_t> changes;
    std::optional<std::size_t> selected;
    int page = 1, dpi = 144;
    bool overlay = false, show_all = false;
    float zoom = 1;
  } compare_;
  Action action_ = Action::None;
  Popup popup_ = Popup::None;
  std::filesystem::path path_;
  std::string entered_path_, range_;
  std::string external_url_;
  int group_size_ = 1;
  std::array<char, 256> password_{};
  Status modal_error_;
  SaveOptions save_options_;
};

}  // namespace vellum::studio
