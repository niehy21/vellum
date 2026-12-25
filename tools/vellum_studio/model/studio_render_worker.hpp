#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "studio_controller.hpp"

namespace vellum::studio {

class StudioRenderWorker {
  using Tile = StudioController::Tile;
  enum class Kind { Page, Tile, Thumbnail };
  struct Job {
    Kind kind;
    std::uint64_t tab_id;
    std::uint64_t revision;
    std::size_t page;
    int dpi;
    content::Rect region{};
    bool operator==(const Job&) const = default;
  };
  struct Completed {
    Job job;
    Result<Tile> result;
    double elapsed_ms;
  };

public:
  explicit StudioRenderWorker(std::function<void()> wake);
  ~StudioRenderWorker();
  StudioRenderWorker(const StudioRenderWorker&) = delete;
  StudioRenderWorker& operator=(const StudioRenderWorker&) = delete;

  // The UI collects cache misses for one frame. A null worker renders synchronously for
  // captures. Otherwise, a successful result without an image means the job is pending.
  class Frame {
  public:
    Frame(StudioController& model, StudioRenderWorker* worker, std::uint64_t tab_id = 0);
    bool synchronous() const { return !worker_; }
    Result<Tile> page(std::size_t index, int dpi);
    Result<Tile> tile(std::size_t index, int dpi, content::Rect region);
    Result<Tile> thumbnail(std::size_t index);
    void submit();

  private:
    Result<Tile> request(Job job);
    StudioController& model_;
    StudioRenderWorker* worker_;
    std::uint64_t tab_id_;
    std::vector<Completed> ready_;
    std::vector<Job> requests_;
  };

private:
  struct Snapshot;
  static Result<Tile> render(StudioController& model, const Job& job);
  void run();

  const std::function<void()> wake_;
  std::uint64_t submitted_tab_ = 0;
  std::uint64_t submitted_revision_ = 0;  // UI thread only.
  std::mutex mutex_;
  std::condition_variable changed_;
  bool stopping_ = false;
  std::unique_ptr<Snapshot> update_;
  std::vector<Job> pending_;
  std::vector<Completed> ready_;
  std::thread thread_;
};

}  // namespace vellum::studio
