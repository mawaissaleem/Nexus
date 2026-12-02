#pragma once

#include "nexus/core/query.hpp"
#include "nexus/core/result.hpp"
#include <cstdint>
#include <ctime>
#include <vector>

namespace nexus::core {

struct RankingWeights {
    // Highest raw score a provider may return (AliasProvider's 2500); scores are divided by it so provider scales
    // and these weights stay independent. rank() warns about anything above it.
    double max_provider_score{2500.0};

    double exact_match{500.0};
    double prefix_match{250.0};
    double provider_relevance_weight{400.0};
    double token_match{50.0};
    // Acronym hit ("vsc" -> Visual Studio Code) with usage, i.e. launched from a query that is a prefix of this one
    // or starts with it: lifted by up to learned_match, reached on a log scale at learned_full_uses launches.
    // rank() keeps the lift below the lowest score an exact title can get, so exact titles still win.
    double learned_match{400.0};
    double learned_full_uses{10.0};
    double usage_boost{5.0};
    // Added on top of the usage boost for apps launched from a similar query: recency_boost at
    // "just used", halving every recency_half_life_days.
    double recency_boost{2.0};
    double recency_half_life_days{7.0};
};

class RankingEngine {
public:
    explicit RankingEngine(RankingWeights weights = RankingWeights{});

    // Re-score and sort results in-place in descending score order
    // `now` (Unix seconds) is a parameter so recency decay is testable without the wall clock.
    void rank(const Query& query, std::vector<SearchResult>& results,
              std::int64_t now = static_cast<std::int64_t>(std::time(nullptr))) const;

    void set_weights(const RankingWeights& weights) { weights_ = weights; }
    [[nodiscard]] const RankingWeights& get_weights() const noexcept { return weights_; }

private:
    RankingWeights weights_;
};

}  // namespace nexus::core
