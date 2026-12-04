// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <condition_variable>
#include <deque>
#include <exception>
#include <filesystem>
#include <functional>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// Decodes images on one worker thread; the drawing thread queues files and takes the results
// (hub_art.cpp: PNGs for the launcher's PixelUploader). A job that fails in any way, a throw
// included (bad_alloc on a huge or damaged file), comes back empty: that piece is missing and its
// page falls back. A stop (the decoder going away) ends the worker after the job in hand, without
// working through the rest of the queue. Pure standard C++, so host tests drive it directly.
namespace JStars::Overlay {

class AsyncDecoder {
public:
    struct Done {
        unsigned gen = 0;
        std::string file;
        int w = 0, h = 0;
        std::vector<unsigned char> rgba; // empty: unreadable
    };
    /// Fills w, h and rgba from the file (or leaves rgba empty). May throw.
    using DecodeFn = std::function<void(const std::filesystem::path&, Done&)>;

    explicit AsyncDecoder(DecodeFn decode) : decode_(std::move(decode)) {}
    AsyncDecoder(const AsyncDecoder&) = delete;
    AsyncDecoder& operator=(const AsyncDecoder&) = delete;
    ~AsyncDecoder() {
        Stop();
    }

    void Queue(unsigned gen, std::string file, std::filesystem::path path) {
        {
            std::lock_guard lock(mu_);
            jobs_.push_back({gen, std::move(file), std::move(path)});
            ++pending_;
            if (!worker_.joinable() && !stopped_) {
                worker_ = std::jthread([this](std::stop_token st) { Run(st); });
            }
        }
        cv_.notify_one();
    }

    std::vector<Done> Take(std::size_t max) {
        std::lock_guard lock(mu_);
        std::vector<Done> out;
        while (!done_.empty() && out.size() < max) {
            out.push_back(std::move(done_.front()));
            done_.pop_front();
            --pending_;
        }
        return out;
    }

    /// Images queued or decoded but not taken yet.
    int Pending() {
        std::lock_guard lock(mu_);
        return pending_;
    }

    /// Ends the worker after the job in hand; the rest of the queue is dropped.
    void Stop() {
        {
            std::lock_guard lock(mu_);
            stopped_ = true;
        }
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        std::lock_guard lock(mu_);
        pending_ -= static_cast<int>(jobs_.size());
        jobs_.clear();
    }

private:
    struct Job {
        unsigned gen;
        std::string file;
        std::filesystem::path path;
    };

    void Run(std::stop_token st) {
        while (!st.stop_requested()) {
            Job job;
            {
                std::unique_lock lock(mu_);
                if (!cv_.wait(lock, st, [&] { return !jobs_.empty(); }) || st.stop_requested()) {
                    return;
                }
                job = std::move(jobs_.front());
                jobs_.pop_front();
            }
            Done d;
            d.gen = job.gen;
            d.file = std::move(job.file);
            try {
                decode_(job.path, d);
            } catch (...) {
                d.w = d.h = 0;
                d.rgba = {};
            }
            if (d.rgba.empty() || d.w <= 0 || d.h <= 0 ||
                d.rgba.size() != static_cast<std::size_t>(d.w) * static_cast<std::size_t>(d.h) * 4) {
                d.w = d.h = 0;
                d.rgba = {};
            }
            std::lock_guard lock(mu_);
            try {
                done_.push_back(std::move(d));
            } catch (...) {
                --pending_; // dropped: the piece stays missing
            }
        }
    }

    DecodeFn decode_;
    std::mutex mu_;
    std::condition_variable_any cv_;
    std::deque<Job> jobs_;
    std::deque<Done> done_;
    int pending_ = 0;
    bool stopped_ = false;
    std::jthread worker_; // last: stopped and joined before the rest goes
};

} // namespace JStars::Overlay
