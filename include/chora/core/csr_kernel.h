#pragma once

// Pure C++17 CSR Graph Kernel & 64-byte cache-line-aligned CHORAVP1 frame codec (CHORA-236).
// Zero I/O, zero thread headers inside src/core/, deterministic across compilers and runs.

#include "chora/core/error.h"
#include "chora/core/sha256.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace chora::core::csr {

// Cache-line-aligned 64-byte CHORAVP1 viewport record.
struct alignas(64) ChoraVp1Record {
    std::uint32_t record_type = 0; // 0 = node, 1 = edge, 2 = contour
    std::uint32_t id = 0;
    std::uint32_t aux_id = 0;      // target node for edge, component/layer for node
    std::uint32_t flags = 0;
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float radius = 1.0f;
    float score = 0.0f;
    float secondary = 0.0f;
    float weight = 0.0f;
    float margin = 0.0f;
    std::uint32_t cluster_id = 0;
    std::uint32_t color_rgba = 0xFFFFFFFFu;
    std::uint32_t degree = 0;
    std::uint32_t reserved0 = 0;
};

static_assert(sizeof(ChoraVp1Record) == 64, "CHORAVP1 record must be exactly 64 bytes");
static_assert(alignof(ChoraVp1Record) == 64, "CHORAVP1 record must be 64-byte cache-line aligned");

// 64-byte CHORAVP1 binary frame header.
struct alignas(64) ChoraVp1Header {
    char magic[8] = {'C', 'H', 'O', 'R', 'A', 'V', 'P', '1'};
    std::uint32_t version = 1;
    std::uint32_t flags = 0;
    std::uint64_t record_count = 0;
    std::array<std::uint8_t, 32> graph_sha256{};
    std::uint64_t reserved = 0;
};

static_assert(sizeof(ChoraVp1Header) == 64, "CHORAVP1 header must be exactly 64 bytes");

struct CsrGraph {
    std::string graph_id;
    std::uint32_t num_nodes = 0;
    bool directed = true;
    std::vector<std::uint32_t> row_ptr; // length num_nodes + 1
    std::vector<std::uint32_t> col_idx; // length num_edges
    std::vector<double> edge_weights;   // length num_edges (default 1.0)

    void validate() const;
    std::size_t num_edges() const { return col_idx.size(); }
    std::size_t estimated_arena_bytes() const;
    std::string graph_sha256() const;
};

struct PageRankResult {
    std::vector<double> scores;
    std::uint32_t iterations = 0;
    bool converged = false;
    double residual_l1 = 0.0;
};

struct ComponentsResult {
    std::vector<std::uint32_t> component_id;
    std::uint32_t count = 0;
};

struct PathResult {
    std::vector<double> values;     // shortest distance (+inf unreachable) or widest capacity (0 unreachable)
    std::vector<std::int32_t> prev; // predecessor node or -1
};

struct PercolationResult {
    std::vector<std::int32_t> activation_round; // -1 if never activated, 0 for seeds
    std::uint32_t total_activated = 0;
    std::uint32_t rounds = 0;
};

struct LayoutResult {
    std::vector<float> x;
    std::vector<float> y;
    std::vector<std::uint32_t> layer;
};

PageRankResult personalized_pagerank(const CsrGraph& g,
                                     const std::vector<double>& personalization = {},
                                     double alpha = 0.85,
                                     double tol = 1e-7,
                                     std::uint32_t max_iter = 200);

std::vector<double> eigenvector_centrality(const CsrGraph& g,
                                           double tol = 1e-7,
                                           std::uint32_t max_iter = 200);

std::vector<double> betweenness_centrality_approx(const CsrGraph& g,
                                                  std::uint32_t sample_sources = 64,
                                                  std::uint64_t master_seed = 0);

ComponentsResult weakly_connected_components(const CsrGraph& g);
ComponentsResult strongly_connected_components(const CsrGraph& g);

PathResult shortest_path_dijkstra(const CsrGraph& g, std::uint32_t source);
PathResult widest_path_exposure(const CsrGraph& g, std::uint32_t source);

PercolationResult threshold_percolation(const CsrGraph& g,
                                        const std::vector<std::uint32_t>& seed_nodes,
                                        const std::vector<double>& thresholds,
                                        std::uint32_t max_rounds = 1000);

LayoutResult layout_force_directed(const CsrGraph& g,
                                   std::uint32_t iterations = 50,
                                   std::uint64_t master_seed = 0);

LayoutResult layout_hierarchical(const CsrGraph& g);

// Lossless deterministic 64-byte CHORAVP1 frame codec.
std::vector<std::uint8_t> encode_choravp1_records(const std::vector<ChoraVp1Record>& records,
                                                  const std::array<std::uint8_t, 32>& graph_sha256,
                                                  std::uint32_t flags = 0);

std::vector<ChoraVp1Record> decode_choravp1_records(const void* data, std::size_t size,
                                                    ChoraVp1Header* out_header = nullptr);

// High-level CSR analysis request/result with arena budget enforcement.
struct CsrAnalyzeOptions {
    std::vector<std::string> operators;
    double alpha = 0.85;
    double tol = 1e-7;
    std::uint32_t max_iter = 200;
    std::vector<double> personalization;
    std::uint32_t source_node = 0;
    std::vector<std::uint32_t> seed_nodes;
    std::vector<double> thresholds;
    std::uint32_t layout_iters = 50;
    std::uint32_t betweenness_samples = 32;
    std::uint64_t master_seed = 0;
    std::size_t arena_cap_bytes = 256ULL * 1024ULL * 1024ULL; // 256 MiB default cap
};

struct CsrAnalyzeResult {
    std::string status = "verified_envelope"; // verified_envelope | budget_exceeded
    std::string graph_id;
    std::string graph_sha256;
    std::string output_sha256;
    std::uint32_t num_nodes = 0;
    std::size_t num_edges = 0;
    std::size_t arena_estimate_bytes = 0;

    bool has_pagerank = false;
    PageRankResult pagerank;
    bool has_eigenvector = false;
    std::vector<double> eigenvector;
    bool has_betweenness = false;
    std::vector<double> betweenness;
    bool has_wcc = false;
    ComponentsResult wcc;
    bool has_scc = false;
    ComponentsResult scc;
    bool has_shortest_path = false;
    PathResult shortest_path;
    bool has_widest_path = false;
    PathResult widest_path;
    bool has_percolation = false;
    PercolationResult percolation;
    bool has_layout = false;
    LayoutResult layout;
    bool has_choravp1 = false;
    std::vector<std::uint8_t> choravp1_bytes;
    std::string choravp1_sha256;
};

CsrAnalyzeResult analyze_csr(const CsrGraph& g, const CsrAnalyzeOptions& opts);

} // namespace chora::core::csr
