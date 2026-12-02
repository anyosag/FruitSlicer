// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
#include "core/JobControl.h"

#include <algorithm>
#include <cmath>
#include <mutex>

namespace fruit {

struct JobControl::Shared {
    std::atomic<bool> cancelled{false};
    Sink sink;
    std::mutex mu;
    double last = 0;
};

// The pieces of shares(): how far each has got, and what each counts for.
struct JobControl::Group {
    JobControl parent;
    std::vector<double> weight;  // adds up to 1
    std::mutex mu;
    std::vector<double> done;  // each piece's own fraction so far (0..1)
};

JobControl::JobControl() : s_(std::make_shared<Shared>()) {}

JobControl::JobControl(Sink sink) : s_(std::make_shared<Shared>()) { s_->sink = std::move(sink); }

const JobControl& JobControl::none() {
    static const JobControl inert(nullptr, 0, 1, true);
    return inert;
}

void JobControl::cancel() const noexcept {
    if (s_) s_->cancelled.store(true, std::memory_order_relaxed);
}

bool JobControl::cancelled() const noexcept { return s_ && s_->cancelled.load(std::memory_order_relaxed); }

const std::atomic<bool>* JobControl::cancelFlag() const noexcept { return s_ ? &s_->cancelled : nullptr; }

void JobControl::check() const {
    if (cancelled()) throw Cancelled();
}

void JobControl::report(std::string_view stage, double f) const {
    if (!s_ || silent_ || !s_->sink) return;
    const double g = begin_ + std::clamp(f, 0.0, 1.0) * (end_ - begin_);
    const std::string labelled = labels_.empty() ? std::string() : labels_ + std::string(stage);
    const std::string_view said = labels_.empty() ? stage : std::string_view(labelled);
    if (group_) {
        // This piece's own fraction, then all of them together through the parent (outside the lock: the
        // parent may be a piece of another group).
        double together = 0;
        {
            std::lock_guard<std::mutex> lock(group_->mu);
            double& d = group_->done[share_];
            d = std::max(d, std::min(g, 1.0));
            for (std::size_t i = 0; i < group_->done.size(); ++i) together += group_->weight[i] * group_->done[i];
        }
        group_->parent.report(said, together);
        return;
    }
    std::lock_guard<std::mutex> lock(s_->mu);
    s_->last = std::max(s_->last, std::min(g, 1.0));
    s_->sink(said, s_->last);
}

JobControl JobControl::sub(double begin, double end) const {
    const double b = begin_ + std::clamp(begin, 0.0, 1.0) * (end_ - begin_);
    const double e = begin_ + std::clamp(end, 0.0, 1.0) * (end_ - begin_);
    return JobControl(s_, b, std::max(b, e), silent_, labels_, group_, share_);
}

JobControl JobControl::sub(double begin, double end, std::string_view label) const {
    JobControl c = sub(begin, end);
    if (!label.empty()) c.labels_ += std::string(label) + "|";
    return c;
}

JobControl JobControl::silent() const { return JobControl(s_, begin_, end_, true, labels_, group_, share_); }

namespace {

// Each weight's part of the whole (they add up to 1): equal parts when no weight is above 0.
std::vector<double> partsOf(const std::vector<double>& weights) {
    const auto usable = [](double w) { return std::isfinite(w) && w > 0 ? w : 0.0; };
    double total = 0;
    for (const double w : weights) total += usable(w);
    std::vector<double> out;
    out.reserve(weights.size());
    for (const double w : weights) out.push_back(total > 0 ? usable(w) / total : 1.0 / static_cast<double>(weights.size()));
    return out;
}

}  // namespace

std::vector<JobControl> JobControl::steps(const std::vector<double>& weights) const {
    std::vector<JobControl> out;
    out.reserve(weights.size());
    double at = 0;
    for (const double part : partsOf(weights)) {
        out.push_back(sub(at, std::min(1.0, at + part)));
        at += part;
    }
    return out;
}

std::vector<JobControl> JobControl::shares(std::size_t n) const { return shares(std::vector<double>(n, 1.0)); }

std::vector<JobControl> JobControl::shares(const std::vector<double>& weights) const {
    auto g = std::make_shared<Group>();
    g->parent = *this;
    g->weight = partsOf(weights);
    g->done.assign(weights.size(), 0.0);
    std::vector<JobControl> out;
    out.reserve(weights.size());
    // Each piece starts with no labels of its own: the parent puts its own before what the piece reports.
    for (std::size_t i = 0; i < weights.size(); ++i) out.push_back(JobControl(s_, 0, 1, silent_, {}, g, i));
    return out;
}

}  // namespace fruit
