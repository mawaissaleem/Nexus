#pragma once

#include "nexus/core/search_provider.hpp"
#include "nexus/index/app_indexer.hpp"
#include "nexus/index/database.hpp"
#include <cstdint>
#include <ctime>
#include <functional>
#include <memory>

namespace nexus::providers {

class ApplicationProvider : public core::ISearchProvider {
public:
    ApplicationProvider(
        std::shared_ptr<index::AppIndexer> indexer, std::shared_ptr<index::Database> db = nullptr,
        // Asked each time a result is executed, so a Settings change applies without a restart.
        std::function<bool()> history_enabled = [] { return true; },
        // Unix seconds "now" for the time-of-day signal; injected so tests never read the wall clock.
        std::function<std::int64_t()> clock = [] { return static_cast<std::int64_t>(std::time(nullptr)); });

    [[nodiscard]] std::string id() const override { return "applications"; }
    [[nodiscard]] std::string name() const override { return "Applications"; }
    [[nodiscard]] std::string description() const override { return "Searches installed desktop applications"; }
    [[nodiscard]] int priority() const override { return 100; }

    std::vector<core::SearchResult> search(const core::Query& query, const std::atomic<bool>& cancel_token) override;

    // Records usage and query history (when history is on) for the launched application.
    utils::Status on_executed(const core::SearchResult& result) override;

private:
    std::shared_ptr<index::AppIndexer> indexer_;
    std::shared_ptr<index::Database> db_;
    std::function<bool()> history_enabled_;
    std::function<std::int64_t()> clock_;
};

}  // namespace nexus::providers
