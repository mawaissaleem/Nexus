#include "nexus/core/ranking_engine.hpp"
#include "nexus/utils/fuzzy.hpp"
#include "nexus/utils/logger.hpp"
#include <algorithm>
#include <cmath>
#include <numeric>
#include <string>
#include <vector>

namespace nexus::core {

RankingEngine::RankingEngine(RankingWeights weights) : weights_(weights) {}

void RankingEngine::rank(const Query& query, std::vector<SearchResult>& results, std::int64_t now) const {
    const std::string& query_norm = query.normalized();

    // Without a learned lift an exact title beats any non-exact one by at least exact_match - provider_relevance_weight
    // (lexical gap minus the largest provider-score difference); personalisation may use only half of it, so no
    // usage/recency value can close the gap. Unused when the gap is <= 0.
    const double usage_cap = 0.5 * std::max(0.0, weights_.exact_match - weights_.provider_relevance_weight);
    // Lowest score any exact title can get: every lexical boost, provider score 0, no usage.
    const auto token_count = static_cast<double>(query.tokens().size());
    const double exact_floor = weights_.exact_match + weights_.prefix_match + (weights_.token_match * token_count);

    // Folded titles, kept for the tie-break so the sort never folds again.
    std::vector<std::string> title_keys;
    title_keys.reserve(results.size());

    for (auto& res : results) {
        double lexical_score = 0.0;
        std::string title_norm = utils::FuzzyMatcher::to_lower(res.title);

        // 1. Exact match boost
        if (title_norm == query_norm) {
            lexical_score += weights_.exact_match;
        }

        // 2. Prefix match boost
        if (utils::FuzzyMatcher::istarts_with(title_norm, query_norm)) {
            lexical_score += weights_.prefix_match;
        }

        // 3. Token match boost
        for (const auto& token : query.tokens()) {
            if (utils::FuzzyMatcher::icontains(title_norm, token)) {
                lexical_score += weights_.token_match;
            }
        }

        // Normalize raw provider score into [0.0, 1.0] and scale by provider_relevance_weight.
        // NaN/inf would break the sort's strict weak ordering (std::clamp passes NaN through): treat as 0.
        if (!std::isfinite(res.score)) {
            NEXUS_LOG_WARN("RankingEngine: non-finite provider score for '" + res.id + "' treated as 0");
            res.score = 0.0;
        } else if (res.score > weights_.max_provider_score && weights_.max_provider_score > 0.0) {
            NEXUS_LOG_WARN("RankingEngine: provider score " + std::to_string(res.score) + " for '" + res.id +
                           "' exceeds max_provider_score; clamped");
        }
        double normalized_relevance = 0.0;
        if (weights_.max_provider_score > 0.0) {
            normalized_relevance = std::clamp(res.score / weights_.max_provider_score, 0.0, 1.0);
        }
        const double relevance = normalized_relevance * weights_.provider_relevance_weight;

        // A direct answer is as good as an exact title. An acronym hit the user keeps launching is lifted the more
        // it was used, or a never-used prefix hit would always bury it; usage-driven, so off with personalisation.
        const bool learned_acronym = usage_cap > 0.0 && res.usage_count > 0 && lexical_score < weights_.prefix_match &&
                                     utils::FuzzyMatcher::is_acronym_match(query_norm, res.title);
        if (res.direct_answer) {
            lexical_score = std::max(lexical_score, weights_.exact_match);
        } else if (learned_acronym) {
            const double habit = std::min(1.0, std::log1p(res.usage_count) / std::log1p(weights_.learned_full_uses));
            // Stops two caps below the exact floor, so even with capped usage on top it never reaches an exact title.
            const double headroom = exact_floor - relevance - (2.0 * usage_cap);
            const double lift = std::min(weights_.learned_match * habit, headroom);
            lexical_score = std::max(lexical_score, lift);
        }

        // 4. Usage boost; 5. recency: exponential decay from the last launch for a similar query
        double usage_score = 0.0;
        if (res.usage_count > 0) {
            usage_score = std::log1p(res.usage_count) * weights_.usage_boost;
            if (res.last_used > 0 && weights_.recency_half_life_days > 0.0) {
                const double age_days = std::max<std::int64_t>(0, now - res.last_used) / 86400.0;
                usage_score += weights_.recency_boost * std::exp2(-age_days / weights_.recency_half_life_days);
            }
            if (res.usage_count >= weights_.time_of_day_min_launches) {
                usage_score += weights_.time_of_day_boost * res.time_of_day_share;
            }
        }
        usage_score = std::min(usage_score, usage_cap);

        res.score = relevance + lexical_score + usage_score;
        title_keys.push_back(std::move(title_norm));
    }

    // Best score first; exact ties go by folded title, id, then provider (ids repeat across providers),
    // so provider order never changes the result.
    std::vector<size_t> order(results.size());
    std::iota(order.begin(), order.end(), size_t{0});
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        if (results[a].score != results[b].score) return results[a].score > results[b].score;
        if (title_keys[a] != title_keys[b]) return title_keys[a] < title_keys[b];
        if (results[a].id != results[b].id) return results[a].id < results[b].id;
        return results[a].provider_id < results[b].provider_id;
    });

    std::vector<SearchResult> sorted;
    sorted.reserve(results.size());
    for (const size_t i : order) sorted.push_back(std::move(results[i]));
    results = std::move(sorted);
}

}  // namespace nexus::core
