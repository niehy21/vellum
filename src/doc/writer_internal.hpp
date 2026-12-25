#pragma once

#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>

#include "vellum/cos/serializer.hpp"
#include "vellum/doc/writer.hpp"

namespace vellum::doc {
struct OptimizeOptions;
struct OptimizeStats;
namespace writer_detail {

using cos::CosArray;
using cos::CosDict;
using cos::CosObject;
using cos::CosRef;
using cos::CosStream;
using Bytes = std::vector<std::byte>;
using View = std::span<const std::byte>;
using Rows = std::map<std::uint32_t, XRefEntry>;

struct Object {
  CosObject value;
  CosRef output;
  bool referenced = false;
};

// A reference is keyed by both number and generation. Stale references must
// never start pointing to a different object as a result of compaction.
class Graph {
public:
  Graph(const Document& doc, std::optional<CosRef> old_encrypt)
      : doc_(doc), old_encrypt_(old_encrypt) {}

  Result<void> collect(const CosDict& trailer, const WriteOptions& opts);
  // Re-trace transformed objects after dropping private data, replacing image
  // pipelines and folding duplicate streams. Retain generation-aware aliases
  // until the writer rewrites references in the trailer and object bodies.
  Result<void> compact(const CosDict& trailer, std::map<CosRef, CosRef> aliases, bool collect);
  void rewrite(CosObject& value) const;
  void rewrite(CosDict& dict) const;

  std::map<CosRef, Object> objects;
  std::set<CosRef> excluded;
  std::uint64_t size = 1;
  bool rewrite_refs = false;

private:
  void enqueue(CosRef ref, bool referenced);
  const Document& doc_;
  std::optional<CosRef> old_encrypt_;
  std::vector<CosRef> pending_;
  std::map<CosRef, CosRef> aliases_;
};

struct Optimization {
  const Document& doc;
  const OptimizeOptions& options;
  OptimizeStats& stats;

  Result<Bytes> run(const WriteOptions& write);
  Result<void> apply(Graph& graph, CosDict& trailer, bool collect);
};

View bytes(std::string_view s);
CosObject integer(std::size_t n);
std::optional<CosRef> ref_for(const CosDict& dict, std::string_view key);
void update_id(CosDict& trailer, View body, const Rows& rows, bool deterministic);
bool eligible(CosRef ref, const CosObject& value, const Graph& graph);

}  // namespace writer_detail

class Writer::Revision {
  using Bytes = writer_detail::Bytes;
  using View = writer_detail::View;
  using Rows = writer_detail::Rows;
  using Graph = writer_detail::Graph;
  using Object = writer_detail::Object;
  using CosObject = cos::CosObject;
  using CosDict = cos::CosDict;
  using CosRef = cos::CosRef;

public:
  Revision(const Document& doc, const WriteOptions& opts);

  Result<Bytes> full(bool linearize = false, writer_detail::Optimization* optimization = nullptr);
  Result<Bytes> incremental();
  // Locate an emitted placeholder by its actual xref row, even if strings
  // or streams in the same revision contain identical bytes.
  std::optional<std::size_t> object_offset(CosRef ref) const {
    const auto it = rows_.find(ref.obj_num);
    if (it == rows_.end() || it->second.type != XRefEntryType::InUse ||
        it->second.field2 != ref.gen_num) {
      return {};
    }
    return static_cast<std::size_t>(it->second.field1);
  }

private:
  void append(std::string_view text) {
    const auto data = writer_detail::bytes(text);
    out_.insert(out_.end(), data.begin(), data.end());
  }
  void begin(CosRef ref);
  Result<void> configure_security(bool incremental);
  Result<void> stream_object(CosRef ref, CosDict dict, View payload);
  Result<void> emit(CosRef ref, CosObject value, const Graph* graph = nullptr);
  Result<bool> reuse(std::uint32_t owner, std::span<Object*> members);
  Result<void> pack(std::span<Object*> members);
  Result<void> write_group(std::uint32_t number, std::span<Object*> members, std::string header,
                           std::string_view body);
  Result<Bytes> linearized(Graph& graph, bool modern, std::size_t batch);
  Result<void> classic();
  Result<void> binary(std::uint32_t number, bool fixed_size = false);
  Result<Bytes> finish(bool modern);
  Result<std::uint32_t> allocate();

  const Document& doc_;
  WriteOptions opts_;
  cos::SerializeOptions syntax_;
  CosDict trailer_;
  crypto::RandomSource rng_;
  std::optional<StandardSecurityHandler> new_security_;
  const StandardSecurityHandler* security_;
  Bytes out_;
  Rows rows_{{0, {XRefEntryType::Free, 0, 65535}}};
  std::uint64_t size_ = 1;
};

}  // namespace vellum::doc
