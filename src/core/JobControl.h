// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
#pragma once
// Progress reporting and cancellation for long-running engine calls.
//
// Long engine functions take `const JobControl& ctl` (default: none(), which
// reports nothing and is never cancelled). Copies of a control share one
// cancel flag and one progress sink. `sub(begin, end)` returns a child whose
// fractions 0..1 land in [begin, end] of its parent, so nested steps report
// a single overall fraction; the fraction the sink sees never goes down.
// Work that runs side by side reports through shares(), not sub().

#include <atomic>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace fruit {

// Thrown by JobControl::check() once the job has been cancelled.
struct Cancelled : std::runtime_error {
    Cancelled() : std::runtime_error("cancelled") {}
};

class JobControl {
public:
    // Receives the current stage name and the overall fraction (0..1). It may
    // be called from engine worker threads, but never concurrently: calls are
    // serialised by the control.
    using Sink = std::function<void(std::string_view stage, double fraction)>;

    JobControl();                    // can be cancelled; reports nowhere
    explicit JobControl(Sink sink);  // can be cancelled; reports to `sink`

    // Never cancelled, reports nothing. The default for engine entry points.
    static const JobControl& none();

    void cancel() const noexcept;
    bool cancelled() const noexcept;
    void check() const;  // throws Cancelled if cancel() was called
    // The flag itself, for code that polls an atomic while it blocks (network
    // transfers). Null for none(), which is never cancelled.
    const std::atomic<bool>* cancelFlag() const noexcept;

    // `f` is a fraction (0..1) of this control's range.
    void report(std::string_view stage, double f) const;
    void step(std::string_view stage, double f) const {
        report(stage, f);
        check();
    }

    // Child covering [begin, end] of this control's range.
    JobControl sub(double begin, double end) const;
    // The same, saying which part of the work it is: what it reports is
    // reported as "label|stage" (after this control's own labels, so
    // "outer|inner|stage"). An empty label adds nothing.
    JobControl sub(double begin, double end, std::string_view label) const;
    // Child sharing the cancel flag but reporting nothing.
    JobControl silent() const;
    // For work that runs side by side: one child per piece, each reporting its
    // own 0..1, and this control reports how far they have got together (each
    // piece counting its weight; equal pieces when no weights are given).
    // Children from sub() would not do: the bar would follow whichever piece
    // has got furthest, and then wait at its end for the others. A piece that
    // has nothing to do reports 1. Stages and labels go through as reported.
    std::vector<JobControl> shares(std::size_t n) const;
    std::vector<JobControl> shares(const std::vector<double>& weights) const;
    // For work done one piece after another: one child per piece, in order,
    // each covering its share of this control's range by its weight (equal
    // shares when no weight is above 0), so a long piece is a long stretch.
    std::vector<JobControl> steps(const std::vector<double>& weights) const;

private:
    struct Shared;
    struct Group;
    JobControl(std::shared_ptr<Shared> s, double begin, double end, bool silent, std::string labels = {},
               std::shared_ptr<Group> group = {}, std::size_t share = 0)
        : s_(std::move(s)),
          begin_(begin),
          end_(end),
          silent_(silent),
          labels_(std::move(labels)),
          group_(std::move(group)),
          share_(share) {}
    std::shared_ptr<Shared> s_;
    double begin_ = 0, end_ = 1;
    bool silent_ = false;
    std::string labels_;  // "a|b|": put before every stage it reports
    // One of shares(): its fractions are its own (0..1), and reach the bar
    // through the group, together with the others'.
    std::shared_ptr<Group> group_;
    std::size_t share_ = 0;
};

}  // namespace fruit
