/* SPDX-License-Identifier: GPL-2.0-or-later */
/******************************************************************************
    Copyright (C) 2026 OBS for Android Contributors

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
******************************************************************************/

#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>

namespace obs_android_ui_profiler {

enum class EventCategory : uint8_t {
	Other = 0,
	Paint,
	UpdateRequest,
	LayoutRequest,
	StylePolish,
};

constexpr int64_t kDefaultPollIntervalNs = 1000000000LL;   // 1 s
constexpr int64_t kDefaultWindowDurationNs = 2000000000LL; // 2 s
constexpr uint64_t kLongTaskThreshold8msUs = 8000ULL;      // 8 ms (120 Hz budget)
constexpr uint64_t kLongTaskThreshold16msUs = 16000ULL;    // 16 ms (60 Hz budget)
constexpr size_t kMaxBucketsPerCategory = 512;
constexpr size_t kMaxTopLongTasks = 3;

struct WidgetStat {
	uint64_t count = 0;
	uint64_t totalSelfUs = 0;
	uint64_t maxSelfUs = 0;
	uint64_t totalInclusiveUs = 0;
	uint64_t maxInclusiveUs = 0;
	uint64_t totalDirtyPixels = 0;
	uint64_t totalDirtyRects = 0;
};

struct CategoryTotals {
	uint64_t count = 0;
	uint64_t totalSelfUs = 0;
	uint64_t totalInclusiveUs = 0;
	uint64_t totalDirtyPixels = 0;
	uint64_t totalDirtyRects = 0;
};

struct LongTaskEntry {
	int eventType = 0;
	std::string eventName;
	std::string targetLabel;
	uint64_t selfUs = 0;
	uint64_t inclusiveUs = 0;
};

struct RankedWidget {
	std::string label;
	WidgetStat stat;
};

struct WindowSummary {
	std::string reason;
	int64_t windowMs = 0;
	CategoryTotals paint;
	CategoryTotals updateRequest;
	CategoryTotals layoutRequest;
	CategoryTotals stylePolish;
	uint64_t longTaskCount8ms = 0;
	uint64_t longTaskCount16ms = 0;
	std::vector<RankedWidget> topPaintByCount;
	std::vector<RankedWidget> topPaintByUs;
	std::vector<RankedWidget> topUpdateRequests;
	std::vector<RankedWidget> topLayoutRequests;
	std::vector<RankedWidget> topStylePolish;
	std::vector<LongTaskEntry> topLongTasks;

	bool hasActivity() const noexcept
	{
		return paint.count > 0 || updateRequest.count > 0 || layoutRequest.count > 0 ||
		       stylePolish.count > 0 || longTaskCount8ms > 0;
	}
};

// Lock-free cached toggle polled at most once per pollIntervalNs.
// Disabled hot path: 2 relaxed atomic loads (plus monotonic clock read by caller),
// zero allocations, zero locks, zero property syscalls between intervals.
struct ToggleState {
	std::atomic<bool> enabled{false};
	std::atomic<int64_t> lastPollNs{-1};

	template<typename QueryFn>
	bool poll(int64_t nowNs, QueryFn &&queryProp, int64_t pollIntervalNs = kDefaultPollIntervalNs) noexcept
	{
		const int64_t last = lastPollNs.load(std::memory_order_relaxed);
		if (last < 0 || (nowNs - last) >= pollIntervalNs) {
			int64_t expected = last;
			if (lastPollNs.compare_exchange_strong(expected, nowNs, std::memory_order_relaxed)) {
				const bool val = queryProp();
				enabled.store(val, std::memory_order_relaxed);
				return val;
			}
		}
		return enabled.load(std::memory_order_relaxed);
	}

	bool cachedEnabled() const noexcept { return enabled.load(std::memory_order_relaxed); }

	void resetForTest() noexcept
	{
		enabled.store(false, std::memory_order_relaxed);
		lastPollNs.store(-1, std::memory_order_relaxed);
	}
};

// Pure-C++17 re-entrant GUI-thread event profiler aggregator.
// All event metadata (target label, event type/name, dirty region) is captured
// before entering QApplication::notify() so receiver destruction during notify()
// can never cause a use-after-free.
class ProfilerEngine {
public:
	struct ActiveFrame {
		int64_t startNs = 0;
		int64_t childTimeNs = 0;
		EventCategory category = EventCategory::Other;
		int eventType = 0;
		const char *eventName = nullptr;
		std::string targetLabel;
		uint64_t dirtyPixels = 0;
		uint64_t dirtyRects = 0;
	};

	explicit ProfilerEngine(int64_t windowDurationNs = kDefaultWindowDurationNs)
		: windowDurationNs_(windowDurationNs)
	{
		stack_.reserve(32);
	}

	void beginEvent(int64_t startNs, EventCategory category, int eventType, const char *eventName,
			const char *targetLabel, uint64_t dirtyPixels = 0, uint64_t dirtyRects = 0)
	{
		if (windowStartNs_ == 0)
			windowStartNs_ = startNs;

		ActiveFrame frame;
		frame.startNs = startNs;
		frame.category = category;
		frame.eventType = eventType;
		frame.eventName = eventName;
		frame.targetLabel = (targetLabel && targetLabel[0] != '\0') ? targetLabel : "<unknown>";
		frame.dirtyPixels = dirtyPixels;
		frame.dirtyRects = dirtyRects;
		stack_.push_back(std::move(frame));
	}

	// Completes the innermost active event. Returns true and populates outSummary
	// if the reporting window elapsed with activity (including inside nested modal
	// event loops such as QDialog::exec(), where stack_ stays non-empty).
	bool endEvent(int64_t endNs, WindowSummary *outSummary = nullptr)
	{
		if (stack_.empty())
			return false;

		ActiveFrame frame = std::move(stack_.back());
		stack_.pop_back();

		const int64_t inclusiveNs = (endNs > frame.startNs) ? (endNs - frame.startNs) : 0;
		const int64_t selfNs = (inclusiveNs > frame.childTimeNs) ? (inclusiveNs - frame.childTimeNs) : 0;

		if (!stack_.empty()) {
			stack_.back().childTimeNs += inclusiveNs;
		}

		const uint64_t inclusiveUs = static_cast<uint64_t>(inclusiveNs / 1000LL);
		const uint64_t selfUs = static_cast<uint64_t>(selfNs / 1000LL);

		recordCompletedFrame(frame, selfUs, inclusiveUs);

		if (windowStartNs_ > 0 && (endNs - windowStartNs_) >= windowDurationNs_) {
			const char *reason = stack_.empty() ? "window" : "modal_window";
			return flush(endNs, reason, outSummary);
		}
		return false;
	}

	bool flush(int64_t nowNs, const char *reason, WindowSummary *outSummary)
	{
		const bool active = hasActivity();
		if (active && outSummary) {
			*outSummary = buildSummary(nowNs, reason ? reason : "flush");
		}
		resetWindow(nowNs);
		return active;
	}

	void resetAll()
	{
		stack_.clear();
		resetWindow(0);
	}

	size_t nestingDepth() const noexcept { return stack_.size(); }

	bool hasActivity() const noexcept
	{
		return paintTotals_.count > 0 || updateTotals_.count > 0 || layoutTotals_.count > 0 ||
		       stylePolishTotals_.count > 0 || longTaskCount8ms_ > 0;
	}

	static std::vector<std::string> formatReport(const WindowSummary &s)
	{
		std::vector<std::string> lines;
		if (!s.hasActivity())
			return lines;

		char buf[512];
		std::snprintf(buf, sizeof(buf),
			      "summary reason=%s win_ms=%lld paint=%llu/%lluus dirty_px=%llu dirty_rects=%llu "
			      "update=%llu/%lluus(self=%lluus) layout=%llu/%lluus style_polish=%llu/%lluus "
			      "long8ms=%llu long16ms=%llu",
			      s.reason.c_str(), static_cast<long long>(s.windowMs),
			      static_cast<unsigned long long>(s.paint.count),
			      static_cast<unsigned long long>(s.paint.totalSelfUs),
			      static_cast<unsigned long long>(s.paint.totalDirtyPixels),
			      static_cast<unsigned long long>(s.paint.totalDirtyRects),
			      static_cast<unsigned long long>(s.updateRequest.count),
			      static_cast<unsigned long long>(s.updateRequest.totalInclusiveUs),
			      static_cast<unsigned long long>(s.updateRequest.totalSelfUs),
			      static_cast<unsigned long long>(s.layoutRequest.count),
			      static_cast<unsigned long long>(s.layoutRequest.totalSelfUs),
			      static_cast<unsigned long long>(s.stylePolish.count),
			      static_cast<unsigned long long>(s.stylePolish.totalSelfUs),
			      static_cast<unsigned long long>(s.longTaskCount8ms),
			      static_cast<unsigned long long>(s.longTaskCount16ms));
		lines.emplace_back(buf);

		if (!s.topPaintByCount.empty()) {
			std::string line = "paint_by_count:";
			for (size_t i = 0; i < s.topPaintByCount.size(); ++i) {
				const auto &item = s.topPaintByCount[i];
				const uint64_t avgUs = item.stat.count ? (item.stat.totalSelfUs / item.stat.count) : 0;
				const uint64_t avgPx =
					item.stat.count ? (item.stat.totalDirtyPixels / item.stat.count) : 0;
				std::snprintf(buf, sizeof(buf), " %zu.%s(n=%llu avg=%lluus max=%lluus avg_px=%llu)",
					      i + 1, item.label.c_str(),
					      static_cast<unsigned long long>(item.stat.count),
					      static_cast<unsigned long long>(avgUs),
					      static_cast<unsigned long long>(item.stat.maxSelfUs),
					      static_cast<unsigned long long>(avgPx));
				line += buf;
			}
			lines.push_back(std::move(line));
		}

		if (!s.topPaintByUs.empty()) {
			std::string line = "paint_by_us:";
			for (size_t i = 0; i < s.topPaintByUs.size(); ++i) {
				const auto &item = s.topPaintByUs[i];
				const uint64_t avgUs = item.stat.count ? (item.stat.totalSelfUs / item.stat.count) : 0;
				const uint64_t avgPx =
					item.stat.count ? (item.stat.totalDirtyPixels / item.stat.count) : 0;
				std::snprintf(buf, sizeof(buf),
					      " %zu.%s(tot=%lluus n=%llu avg=%lluus max=%lluus avg_px=%llu)", i + 1,
					      item.label.c_str(),
					      static_cast<unsigned long long>(item.stat.totalSelfUs),
					      static_cast<unsigned long long>(item.stat.count),
					      static_cast<unsigned long long>(avgUs),
					      static_cast<unsigned long long>(item.stat.maxSelfUs),
					      static_cast<unsigned long long>(avgPx));
				line += buf;
			}
			lines.push_back(std::move(line));
		}

		if (!s.topUpdateRequests.empty()) {
			std::string line = "update_req:";
			for (size_t i = 0; i < s.topUpdateRequests.size(); ++i) {
				const auto &item = s.topUpdateRequests[i];
				std::snprintf(buf, sizeof(buf), " %zu.%s(n=%llu tot=%lluus self=%lluus max=%lluus)",
					      i + 1, item.label.c_str(),
					      static_cast<unsigned long long>(item.stat.count),
					      static_cast<unsigned long long>(item.stat.totalInclusiveUs),
					      static_cast<unsigned long long>(item.stat.totalSelfUs),
					      static_cast<unsigned long long>(item.stat.maxInclusiveUs));
				line += buf;
			}
			lines.push_back(std::move(line));
		}

		if (!s.topLayoutRequests.empty()) {
			std::string line = "layout_req:";
			for (size_t i = 0; i < s.topLayoutRequests.size(); ++i) {
				const auto &item = s.topLayoutRequests[i];
				const uint64_t avgUs = item.stat.count ? (item.stat.totalSelfUs / item.stat.count) : 0;
				std::snprintf(buf, sizeof(buf), " %zu.%s(n=%llu tot=%lluus avg=%lluus max=%lluus)",
					      i + 1, item.label.c_str(),
					      static_cast<unsigned long long>(item.stat.count),
					      static_cast<unsigned long long>(item.stat.totalSelfUs),
					      static_cast<unsigned long long>(avgUs),
					      static_cast<unsigned long long>(item.stat.maxSelfUs));
				line += buf;
			}
			lines.push_back(std::move(line));
		}

		if (!s.topStylePolish.empty()) {
			std::string line = "style_polish:";
			for (size_t i = 0; i < s.topStylePolish.size(); ++i) {
				const auto &item = s.topStylePolish[i];
				const uint64_t avgUs = item.stat.count ? (item.stat.totalSelfUs / item.stat.count) : 0;
				std::snprintf(buf, sizeof(buf), " %zu.%s(n=%llu tot=%lluus avg=%lluus max=%lluus)",
					      i + 1, item.label.c_str(),
					      static_cast<unsigned long long>(item.stat.count),
					      static_cast<unsigned long long>(item.stat.totalSelfUs),
					      static_cast<unsigned long long>(avgUs),
					      static_cast<unsigned long long>(item.stat.maxSelfUs));
				line += buf;
			}
			lines.push_back(std::move(line));
		}

		if (!s.topLongTasks.empty()) {
			std::string line = "long_tasks:";
			for (size_t i = 0; i < s.topLongTasks.size(); ++i) {
				const auto &lt = s.topLongTasks[i];
				std::snprintf(buf, sizeof(buf), " %zu.%s:%s(self=%lluus incl=%lluus)", i + 1,
					      lt.eventName.c_str(), lt.targetLabel.c_str(),
					      static_cast<unsigned long long>(lt.selfUs),
					      static_cast<unsigned long long>(lt.inclusiveUs));
				line += buf;
			}
			lines.push_back(std::move(line));
		}

		return lines;
	}

private:
	static void addToBucket(std::unordered_map<std::string, WidgetStat> &map, const std::string &label,
				uint64_t selfUs, uint64_t inclusiveUs, uint64_t dirtyPixels, uint64_t dirtyRects)
	{
		auto it = map.find(label);
		if (it == map.end()) {
			if (map.size() >= kMaxBucketsPerCategory) {
				it = map.emplace("<other>", WidgetStat{}).first;
			} else {
				it = map.emplace(label, WidgetStat{}).first;
			}
		}
		WidgetStat &st = it->second;
		st.count++;
		st.totalSelfUs += selfUs;
		if (selfUs > st.maxSelfUs)
			st.maxSelfUs = selfUs;
		st.totalInclusiveUs += inclusiveUs;
		if (inclusiveUs > st.maxInclusiveUs)
			st.maxInclusiveUs = inclusiveUs;
		st.totalDirtyPixels += dirtyPixels;
		st.totalDirtyRects += dirtyRects;
	}

	static void addTotals(CategoryTotals &totals, uint64_t selfUs, uint64_t inclusiveUs, uint64_t dirtyPixels,
			      uint64_t dirtyRects) noexcept
	{
		totals.count++;
		totals.totalSelfUs += selfUs;
		totals.totalInclusiveUs += inclusiveUs;
		totals.totalDirtyPixels += dirtyPixels;
		totals.totalDirtyRects += dirtyRects;
	}

	void recordCompletedFrame(const ActiveFrame &frame, uint64_t selfUs, uint64_t inclusiveUs)
	{
		switch (frame.category) {
		case EventCategory::Paint:
			addTotals(paintTotals_, selfUs, inclusiveUs, frame.dirtyPixels, frame.dirtyRects);
			addToBucket(paintMap_, frame.targetLabel, selfUs, inclusiveUs, frame.dirtyPixels,
				    frame.dirtyRects);
			break;
		case EventCategory::UpdateRequest:
			addTotals(updateTotals_, selfUs, inclusiveUs, 0, 0);
			addToBucket(updateMap_, frame.targetLabel, selfUs, inclusiveUs, 0, 0);
			break;
		case EventCategory::LayoutRequest:
			addTotals(layoutTotals_, selfUs, inclusiveUs, 0, 0);
			addToBucket(layoutMap_, frame.targetLabel, selfUs, inclusiveUs, 0, 0);
			break;
		case EventCategory::StylePolish:
			addTotals(stylePolishTotals_, selfUs, inclusiveUs, 0, 0);
			addToBucket(stylePolishMap_, frame.targetLabel, selfUs, inclusiveUs, 0, 0);
			break;
		case EventCategory::Other:
			break;
		}

		// Use selfUs for GUI long-task attribution so nested modal event loops
		// (e.g. QDialog::exec() inside a click handler) do not falsely blame outer events.
		if (selfUs > kLongTaskThreshold8msUs) {
			longTaskCount8ms_++;
			if (selfUs > kLongTaskThreshold16msUs)
				longTaskCount16ms_++;

			LongTaskEntry entry;
			entry.eventType = frame.eventType;
			if (frame.eventName && frame.eventName[0] != '\0') {
				entry.eventName = frame.eventName;
			} else {
				char ebuf[32];
				std::snprintf(ebuf, sizeof(ebuf), "Event(%d)", frame.eventType);
				entry.eventName = ebuf;
			}
			entry.targetLabel = frame.targetLabel;
			entry.selfUs = selfUs;
			entry.inclusiveUs = inclusiveUs;

			auto pos = std::find_if(topLongTasks_.begin(), topLongTasks_.end(),
						[&](const LongTaskEntry &existing) {
							if (entry.selfUs != existing.selfUs)
								return entry.selfUs > existing.selfUs;
							return entry.inclusiveUs > existing.inclusiveUs;
						});
			if (pos != topLongTasks_.end() || topLongTasks_.size() < kMaxTopLongTasks) {
				topLongTasks_.insert(pos, std::move(entry));
				if (topLongTasks_.size() > kMaxTopLongTasks)
					topLongTasks_.resize(kMaxTopLongTasks);
			}
		}
	}

	template<typename CompareFn>
	static std::vector<RankedWidget> topN(const std::unordered_map<std::string, WidgetStat> &map, size_t n,
					      CompareFn &&cmp)
	{
		std::vector<RankedWidget> out;
		out.reserve(map.size());
		for (const auto &kv : map) {
			out.push_back(RankedWidget{kv.first, kv.second});
		}
		if (out.size() > n) {
			std::partial_sort(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(n), out.end(), cmp);
			out.resize(n);
		} else {
			std::sort(out.begin(), out.end(), cmp);
		}
		return out;
	}

	WindowSummary buildSummary(int64_t nowNs, const char *reason) const
	{
		WindowSummary s;
		s.reason = reason;
		s.windowMs = (windowStartNs_ > 0 && nowNs > windowStartNs_) ? ((nowNs - windowStartNs_) / 1000000LL) : 0;
		s.paint = paintTotals_;
		s.updateRequest = updateTotals_;
		s.layoutRequest = layoutTotals_;
		s.stylePolish = stylePolishTotals_;
		s.longTaskCount8ms = longTaskCount8ms_;
		s.longTaskCount16ms = longTaskCount16ms_;

		s.topPaintByCount = topN(paintMap_, 5, [](const RankedWidget &a, const RankedWidget &b) {
			if (a.stat.count != b.stat.count)
				return a.stat.count > b.stat.count;
			if (a.stat.totalSelfUs != b.stat.totalSelfUs)
				return a.stat.totalSelfUs > b.stat.totalSelfUs;
			return a.label < b.label;
		});

		s.topPaintByUs = topN(paintMap_, 5, [](const RankedWidget &a, const RankedWidget &b) {
			if (a.stat.totalSelfUs != b.stat.totalSelfUs)
				return a.stat.totalSelfUs > b.stat.totalSelfUs;
			if (a.stat.count != b.stat.count)
				return a.stat.count > b.stat.count;
			return a.label < b.label;
		});

		s.topUpdateRequests = topN(updateMap_, 3, [](const RankedWidget &a, const RankedWidget &b) {
			if (a.stat.totalInclusiveUs != b.stat.totalInclusiveUs)
				return a.stat.totalInclusiveUs > b.stat.totalInclusiveUs;
			if (a.stat.count != b.stat.count)
				return a.stat.count > b.stat.count;
			return a.label < b.label;
		});

		s.topLayoutRequests = topN(layoutMap_, 3, [](const RankedWidget &a, const RankedWidget &b) {
			if (a.stat.totalSelfUs != b.stat.totalSelfUs)
				return a.stat.totalSelfUs > b.stat.totalSelfUs;
			if (a.stat.count != b.stat.count)
				return a.stat.count > b.stat.count;
			return a.label < b.label;
		});

		s.topStylePolish = topN(stylePolishMap_, 3, [](const RankedWidget &a, const RankedWidget &b) {
			if (a.stat.totalSelfUs != b.stat.totalSelfUs)
				return a.stat.totalSelfUs > b.stat.totalSelfUs;
			if (a.stat.count != b.stat.count)
				return a.stat.count > b.stat.count;
			return a.label < b.label;
		});

		s.topLongTasks = topLongTasks_;
		return s;
	}

	void resetWindow(int64_t newStartNs)
	{
		windowStartNs_ = newStartNs;
		paintTotals_ = {};
		updateTotals_ = {};
		layoutTotals_ = {};
		stylePolishTotals_ = {};
		paintMap_.clear();
		updateMap_.clear();
		layoutMap_.clear();
		stylePolishMap_.clear();
		longTaskCount8ms_ = 0;
		longTaskCount16ms_ = 0;
		topLongTasks_.clear();
	}

	int64_t windowDurationNs_ = kDefaultWindowDurationNs;
	int64_t windowStartNs_ = 0;
	std::vector<ActiveFrame> stack_;

	CategoryTotals paintTotals_;
	CategoryTotals updateTotals_;
	CategoryTotals layoutTotals_;
	CategoryTotals stylePolishTotals_;

	std::unordered_map<std::string, WidgetStat> paintMap_;
	std::unordered_map<std::string, WidgetStat> updateMap_;
	std::unordered_map<std::string, WidgetStat> layoutMap_;
	std::unordered_map<std::string, WidgetStat> stylePolishMap_;

	uint64_t longTaskCount8ms_ = 0;
	uint64_t longTaskCount16ms_ = 0;
	std::vector<LongTaskEntry> topLongTasks_;
};

} // namespace obs_android_ui_profiler

#ifdef __ANDROID__

class QEvent;
class QObject;

class OBSAndroidUiProfilerScope {
public:
	OBSAndroidUiProfilerScope(QObject *receiver, QEvent *event) noexcept;
	~OBSAndroidUiProfilerScope() noexcept { finish(); }

	OBSAndroidUiProfilerScope(const OBSAndroidUiProfilerScope &) = delete;
	OBSAndroidUiProfilerScope &operator=(const OBSAndroidUiProfilerScope &) = delete;

	void finish() noexcept;

private:
	bool active_ = false;
};

void OBSAndroidUiProfilerFlush(const char *reason) noexcept;

#endif
