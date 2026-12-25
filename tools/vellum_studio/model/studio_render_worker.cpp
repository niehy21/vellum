#include "studio_render_worker.hpp"

#include <algorithm>
#include <cmath>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <utility>

#include "vellum/crypto/primitives.hpp"

namespace vellum::studio {

struct StudioRenderWorker::Snapshot {
  std::shared_ptr<const std::vector<std::byte>> bytes;
  std::string password;
  std::optional<doc::Document> edited;

  std::map<cos::CosRef, bool> layers;
  explicit Snapshot(const StudioController& model) : layers(model.layer_overrides_) {
    if (model.is_modified()) {
      // Unsaved changes live in the object table, not the input bytes. Document copies
      // own their mutable resolver caches and share immutable stream data and backing.
      edited = model.document_;
    } else if (model.is_open()) {
      bytes = model.document_->shared_input();
      password = model.password_;
    }
  }

  ~Snapshot() { crypto::secure_zero(std::as_writable_bytes(std::span(password))); }

  Result<void> open(StudioController& model) {
    if (edited) {
      model.document_ = std::move(edited);
    } else if (bytes) {
      auto opened = doc::Document::open(*bytes, {.password = std::move(password)});
      if (!opened) {
        return opened.error();
      }
      model.document_ = std::move(opened.value());
    } else {
      return {};  // Closed.
    }
    auto pages = doc::list_pages(*model.document_);
    if (!pages) {
      return pages.error();
    }
    model.layer_overrides_ = std::move(layers);
    model.pages_ = std::move(pages.value());
    return {};
  }
};

StudioRenderWorker::StudioRenderWorker(std::function<void()> wake)
    : wake_(std::move(wake)), thread_(&StudioRenderWorker::run, this) {}

StudioRenderWorker::~StudioRenderWorker() {
  {
    std::lock_guard lock(mutex_);
    stopping_ = true;
  }
  changed_.notify_one();
  thread_.join();
}

StudioRenderWorker::Frame::Frame(StudioController& model, StudioRenderWorker* worker,
                                 std::uint64_t tab_id)
    : model_(model), worker_(worker), tab_id_(tab_id) {
  if (worker_) {
    std::lock_guard lock(worker_->mutex_);
    ready_.swap(worker_->ready_);
  }
}

Result<StudioRenderWorker::Tile> StudioRenderWorker::Frame::page(std::size_t index, int dpi) {
  return request({Kind::Page, tab_id_, model_.revision(), index, dpi});
}

Result<StudioRenderWorker::Tile> StudioRenderWorker::Frame::tile(std::size_t index, int dpi,
                                                                 content::Rect region) {
  // A NaN would make a job unequal to itself, so its completion could never retire it.
  if (!std::isfinite(region.x0) || !std::isfinite(region.y0) || !std::isfinite(region.x1) ||
      !std::isfinite(region.y1) || region.empty()) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid or empty raster region"};
  }
  return request({Kind::Tile, tab_id_, model_.revision(), index, dpi, region});
}

Result<StudioRenderWorker::Tile> StudioRenderWorker::Frame::thumbnail(std::size_t index) {
  return request({Kind::Thumbnail, tab_id_, model_.revision(), index, 0});
}

Result<StudioRenderWorker::Tile> StudioRenderWorker::Frame::request(Job job) {
  if (!worker_) {
    return render(model_, job);
  }
  if (auto it = std::ranges::find(ready_, job, &Completed::job); it != ready_.end()) {
    if (job.kind != Kind::Thumbnail && it->result) {
      model_.last_render_ms_ = it->elapsed_ms;
    }
    return it->result;
  }
  // The sidebar draws first, so collect the entire frame before waking the worker.
  if (job.kind == Kind::Thumbnail) {
    if (std::ranges::count(requests_, Kind::Thumbnail, &Job::kind) <
            static_cast<std::ptrdiff_t>(StudioController::thumbnail_capacity) &&
        std::ranges::find(requests_, job) == requests_.end()) {
      requests_.push_back(job);
    }
  } else {
    // Keep the latest resolution/region for each visible page. Limit outstanding
    // work per frame even if hundreds of miniature pages fit on screen.
    std::erase_if(requests_, [&](const Job& other) {
      return other.kind == job.kind && other.page == job.page;
    });
    if (std::ranges::count(requests_, job.kind, &Job::kind) >= 16)
      return Tile{};
    const auto at =
        std::ranges::find_if(requests_, [&](const Job& other) { return other.kind > job.kind; });
    requests_.insert(at, job);
  }
  return Tile{};
}

void StudioRenderWorker::Frame::submit() {
  if (!worker_) {
    return;
  }
  const auto revision = model_.revision();
  // The viewport supplies the visible set, which can span several pages.
  std::erase_if(requests_, [&](const Job& job) { return job.revision != revision; });
  std::unique_ptr<Snapshot> snapshot;
  if (worker_->submitted_revision_ != revision || worker_->submitted_tab_ != tab_id_) {
    snapshot = std::make_unique<Snapshot>(model_);
    worker_->submitted_tab_ = tab_id_;
    worker_->submitted_revision_ = revision;
  }
  {
    std::lock_guard lock(worker_->mutex_);
    if (snapshot) {
      worker_->update_.swap(snapshot);
    }
    // A result may have arrived since this frame polled. Don't queue it twice.
    std::erase_if(worker_->ready_,
                  [&](const Completed& done) { return std::erase(requests_, done.job) == 0; });
    worker_->pending_.swap(requests_);
    if (!worker_->update_ && worker_->pending_.empty()) {
      return;
    }
  }
  worker_->changed_.notify_one();
}

Result<StudioRenderWorker::Tile> StudioRenderWorker::render(StudioController& model,
                                                            const Job& job) {
  if (job.kind == Kind::Tile) {
    return model.render_page_region(job.page, job.dpi, job.region);
  }
  auto image = job.kind == Kind::Page ? model.render_page_at_dpi(job.page, job.dpi)
                                      : model.render_thumbnail(job.page);
  if (!image) {
    return image.error();
  }
  return Tile{std::move(image.value()), model.page_bounds(job.page), job.dpi};
}

void StudioRenderWorker::run() {
  // The borrowed input must outlive the document, including during shutdown.
  std::unique_ptr<Snapshot> snapshot;
  // This persistent controller owns the worker's private ResourceCache.
  // Each revision (including a close) clears it before releasing the snapshot.
  StudioController model;
  Result<void> opened;
  for (;;) {
    Job job{};
    {
      std::unique_lock lock(mutex_);
      changed_.wait(lock, [&] { return stopping_ || update_ || !pending_.empty(); });
      if (stopping_) {
        return;
      }
      if (update_) {
        auto next = std::move(update_);
        lock.unlock();
        model.close();
        snapshot = std::move(next);
        try {
          opened = snapshot->open(model);
        } catch (const std::bad_alloc&) {
          opened = Error{ErrorCode::ContainerLimitExceeded, 0, "Insufficient memory opening PDF"};
        }
        continue;
      }
      // Leave the running job in the set until completion. Replacing that set
      // cancels superseded jobs without ever waiting for an active decode.
      job = pending_.front();
    }
    Result<Tile> result = Tile{};
    try {
      if (job.kind != Kind::Thumbnail) {
        model.go_to_page(job.page);
      }
      result = opened ? render(model, job) : Result<Tile>{opened.error()};
    } catch (const std::bad_alloc&) {
      result = Error{ErrorCode::ContainerLimitExceeded, 0, "Insufficient memory rendering page"};
    }
    {
      std::lock_guard lock(mutex_);
      if (stopping_ || !std::erase(pending_, job)) {
        continue;
      }
      ready_.push_back({job, std::move(result), model.last_render_ms()});
    }
    if (wake_) {
      wake_();
    }
  }
}

}  // namespace vellum::studio
