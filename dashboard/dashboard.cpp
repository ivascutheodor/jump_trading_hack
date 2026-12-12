/*
 * Live dashboard for the observer (Dear ImGui + ImPlot).
 *
 * Live:    observer PID | dashboard
 * Replay:  dashboard FILE...          plays recorded results, one line per second
 * Picture: dashboard --shot OUT.ppm SECONDS FILE...
 *
 * A line {"label":"..."} in the input starts a new run with that name.
 */
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "backends/imgui_impl_glfw.h"
#include "backends/imgui_impl_opengl3.h"
#include "backends/imgui_impl_opengl3_loader.h"
#include "imgui.h"
#include "implot.h"

#ifndef GL_RENDERER
#define GL_RENDERER 0x1F01
#endif

static constexpr int kBuckets = 5;
static constexpr double kFramesPerSecond = 20;
static constexpr size_t kMaxSamples = 600;

static const ImU32 kBackground = IM_COL32(11, 14, 20, 255);
static const ImU32 kCard = IM_COL32(20, 25, 34, 255);
static const ImU32 kBorder = IM_COL32(34, 41, 54, 255);
static const ImU32 kText = IM_COL32(232, 236, 243, 255);
static const ImU32 kMuted = IM_COL32(132, 143, 160, 255);
static const ImU32 kFaint = IM_COL32(70, 82, 102, 255);
static const ImU32 kBlue = IM_COL32(74, 158, 255, 255);
static const ImU32 kOrange = IM_COL32(255, 138, 76, 255);
static const ImU32 kGreen = IM_COL32(34, 197, 160, 255);
static const ImU32 kViolet = IM_COL32(160, 142, 250, 255);
static const ImU32 kYellow = IM_COL32(240, 187, 64, 255);
static const ImU32 kRed = IM_COL32(246, 92, 92, 255);
static const ImU32 kSlate = IM_COL32(52, 63, 82, 255);

struct Call {
	std::string name;
	double count = 0, p50 = 0, p99 = 0, max = 0;
};

struct Sample {
	double time = 0; /* seconds since the dashboard started */
	int run = 0, pid = 0;
	double calls = 0, cpu = 0, running = 0, blocked = 0, runnable = 0;
	double wait_p99 = 0, age_p50 = 0;
	double buckets[kBuckets] = {};
	std::vector<std::pair<int, double>> fine; /* bucket of the observer, number of calls */
	std::vector<Call> call; /* the one that takes the most time first */
};

static std::deque<Sample> samples;
static std::vector<std::string> run_names = {""};
static std::vector<double> run_starts = {0};
static ImFont *font_regular, *font_bold;

/* ------------------------------------------------------------------ input */

static double number(const char *text, const char *key)
{
	const char *found = text ? strstr(text, key) : nullptr;
	return found ? strtod(found + strlen(key), nullptr) : 0;
}

static void add_line(const std::string &text, double now)
{
	const char *line = text.c_str();
	char name[64];

	if (sscanf(line, "{\"label\":\"%63[^\"]", name) == 1) {
		run_names.push_back(name);
		run_starts.push_back(now);
		return;
	}
	const char *at = strstr(line, "\"syscall_duration_histogram\":[");
	if (!at)
		return;

	Sample s;
	s.time = now;
	s.run = run_names.size() - 1;
	s.pid = number(line, "\"pid\":");
	s.calls = number(line, "\"syscall_count\":");
	at = strchr(at, '[');
	for (double &bucket : s.buckets) {
		char *end;
		bucket = strtod(at + 1, &end);
		at = end;
	}
	for (at = strstr(line, "{\"name\":\""); at; at = strstr(at + 1, "{\"name\":\"")) {
		if (sscanf(at, "{\"name\":\"%63[^\"]", name) != 1)
			break;
		Call call{name, number(at, "\"count\":"), number(at, "\"p50_us\":"),
			  number(at, "\"p99_us\":"), number(at, "\"max_us\":")};
		if (call.name == "message_age")
			s.age_p50 = call.p50;
		else
			s.call.push_back(call);
	}
	std::stable_sort(s.call.begin(), s.call.end(), [](const Call &a, const Call &b) {
		return a.count * a.p50 > b.count * b.p50;
	});
	if ((at = strstr(line, "\"duration_buckets\":["))) {
		int bucket, size;
		double count;
		for (at = strchr(at, '[') + 1; sscanf(at, "[%d,%lf]%n", &bucket, &count, &size) == 2;
		     at += at[size] == ',' ? size + 1 : size)
			s.fine.emplace_back(bucket, count);
	}
	const char *scheduler = strstr(line, "\"scheduler\":");
	const char *delay = strstr(line, "\"run_delay\":");
	s.cpu = number(scheduler, "\"cpu_percent\":");
	s.running = number(scheduler, "\"running_us\":");
	s.blocked = number(scheduler, "\"blocked_us\":");
	s.runnable = number(scheduler, "\"runnable_us\":");
	if (number(delay, "\"count\":") > 0)
		s.wait_p99 = number(delay, "\"p99_us\":");
	if (s.calls + s.running + s.blocked + s.runnable <= 0)
		return; /* the process is gone */
	samples.push_back(s);
	if (samples.size() > kMaxSamples)
		samples.pop_front();
}

/* Reads whatever the observer has written, without waiting. */
static bool read_input(double now)
{
	static std::string pending;
	char buffer[65536];
	pollfd input = {STDIN_FILENO, POLLIN, 0};

	while (poll(&input, 1, 0) > 0) {
		ssize_t size = read(STDIN_FILENO, buffer, sizeof(buffer));
		if (size <= 0)
			return false; /* the observer is gone; keep the picture */
		pending.append(buffer, size);
		for (size_t end; (end = pending.find('\n')) != std::string::npos;) {
			add_line(pending.substr(0, end), now);
			pending.erase(0, end + 1);
		}
	}
	return true;
}

/* ------------------------------------------------------------- formatting */

static std::string format(const char *pattern, double value, const char *unit = "")
{
	char text[48];
	snprintf(text, sizeof(text), pattern, value);
	return std::string(text) + unit;
}

static std::string duration(double us)
{
	if (us <= 0)
		return "-";
	if (us < 1e3)
		return format(us < 10 ? "%.1f" : "%.0f", us, " us");
	if (us < 1e6)
		return format(us < 1e4 ? "%.1f" : "%.0f", us / 1e3, " ms");
	return format("%.1f", us / 1e6, " s");
}

static std::string thousands(double value)
{
	std::string text = format("%.0f", value);
	for (int i = (int)text.size() - 3; i > 0; i -= 3)
		text.insert(i, ",");
	return text;
}

static int duration_tick(double value, char *out, int size, void *)
{
	if (value <= 0)
		return snprintf(out, size, "0");
	if (value < 1e3)
		return snprintf(out, size, "%g us", value);
	if (value < 1e6)
		return snprintf(out, size, "%g ms", value / 1e3);
	return snprintf(out, size, "%g s", value / 1e6);
}

static int count_tick(double value, char *out, int size, void *)
{
	return value >= 1000 ? snprintf(out, size, "%gk", value / 1000)
			     : snprintf(out, size, "%g", value);
}

static int percent_tick(double value, char *out, int size, void *)
{
	return snprintf(out, size, "%g%%", value);
}

static int ago_tick(double value, char *out, int size, void *right_edge)
{
	double ago = *(double *)right_edge - value;
	return ago < 0.5 ? snprintf(out, size, "now") : snprintf(out, size, "-%.0f s", ago);
}

/* ---------------------------------------------------------------- drawing */

static ImU32 with_alpha(ImU32 color, double alpha)
{
	return (color & ~IM_COL32_A_MASK) | ((ImU32)(alpha * 255) << IM_COL32_A_SHIFT);
}

static void text_at(ImVec2 at, ImFont *font, float size, ImU32 color, const std::string &text)
{
	ImGui::GetWindowDrawList()->AddText(font, size, at, color, text.c_str());
}

static float text_width(ImFont *font, float size, const std::string &text)
{
	return font->CalcTextSizeA(size, FLT_MAX, 0, text.c_str()).x;
}

static void card(ImVec2 at, ImVec2 size)
{
	ImDrawList *draw = ImGui::GetWindowDrawList();
	ImVec2 end(at.x + size.x, at.y + size.y);
	draw->AddRectFilled(at, end, kCard, 12);
	draw->AddRect(at, end, kBorder, 12);
}

/* Part of the time axis that is on screen. */
struct View {
	double left, right;
};

typedef double (*Value)(const Sample &);

/* Points of one run up to the right edge. The last one moves between samples. */
static void line_points(Value value, int run, const View &view, std::vector<double> &xs,
			std::vector<double> &ys)
{
	xs.clear();
	ys.clear();
	for (const Sample &s : samples) {
		if (s.run != run || s.time < view.left - 2)
			continue;
		if (s.time > view.right) {
			if (!xs.empty()) {
				double part = (view.right - xs.back()) / (s.time - xs.back());
				ys.push_back(ys.back() + part * (value(s) - ys.back()));
				xs.push_back(view.right);
			}
			break;
		}
		xs.push_back(s.time);
		ys.push_back(value(s));
	}
}

static void sparkline(ImVec2 at, ImVec2 size, Value value, ImU32 color, const View &view)
{
	ImDrawList *draw = ImGui::GetWindowDrawList();
	std::vector<double> xs, ys;
	std::vector<ImVec2> points;
	double top = 0;

	line_points(value, run_names.size() - 1, view, xs, ys);
	double left = std::max(view.left, run_starts.back()), span = std::max(view.right - left, 8.0);
	for (double y : ys)
		top = std::max(top, y);
	if (top <= 0)
		return;
	for (size_t i = 0; i < xs.size(); i++)
		if (xs[i] >= view.left)
			points.emplace_back(at.x + size.x * (1 - (view.right - xs[i]) / span),
					    at.y + size.y * (1 - ys[i] / top));
	if (points.size() < 2)
		return;
	draw->AddPolyline(points.data(), points.size(), with_alpha(color, 0.9), 0, 1.8f);
	draw->AddCircleFilled(points.back(), 3, color);
}

static void kpi(ImVec2 at, ImVec2 size, const std::string &name, const std::string &value, Value series,
		ImU32 color, const View &view)
{
	card(at, size);
	ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(at.x + 22, at.y + 24), 4, color);
	text_at(ImVec2(at.x + 34, at.y + 14), font_regular, 16, kMuted, name);
	text_at(ImVec2(at.x + 17, at.y + 41), font_bold, 36, kText, value);
	sparkline(ImVec2(at.x + size.x * 0.58f, at.y + 48), ImVec2(size.x * 0.42f - 20, size.y - 68), series,
		  color, view);
}

struct ChartStyle {
	ImPlotFormatter y_format;
	double y_top;
	double y_bottom; /* above 0: logarithmic axis */
};

/* Opens a card with a title and a plot in it. */
static bool begin_chart(const char *title, const char *note, ImVec2 at, ImVec2 size, View &view,
			const ChartStyle &style)
{
	static std::vector<double> ticks, levels;

	card(at, size);
	text_at(ImVec2(at.x + 18, at.y + 13), font_bold, 18, kText, title);
	if (note)
		text_at(ImVec2(at.x + size.x - 18 - text_width(font_regular, 15, note), at.y + 15),
			font_regular, 15, kMuted, note);
	ImGui::SetCursorScreenPos(ImVec2(at.x + 10, at.y + 42));
	if (!ImPlot::BeginPlot(title, ImVec2(size.x - 24, size.y - 50),
			       ImPlotFlags_NoTitle | ImPlotFlags_NoLegend | ImPlotFlags_NoMouseText |
				       ImPlotFlags_NoInputs | ImPlotFlags_NoFrame))
		return false;
	ImPlot::SetupAxes(nullptr, nullptr, ImPlotAxisFlags_NoTickMarks | ImPlotAxisFlags_NoGridLines,
			  ImPlotAxisFlags_NoTickMarks);
	ImPlot::SetupAxisLimits(ImAxis_X1, view.left, view.right, ImPlotCond_Always);
	/* Round distances from the right edge, so the labels stay still. */
	double span = view.right - view.left, step = span > 45 ? 15 : span > 20 ? 10 : 5;
	ticks.clear();
	for (double ago = 0; ago < span - step * 0.2; ago += step)
		ticks.push_back(view.right - ago);
	ImPlot::SetupAxisFormat(ImAxis_X1, ago_tick, &view.right);
	ImPlot::SetupAxisTicks(ImAxis_X1, ticks.data(), ticks.size());
	ImPlot::SetupAxisFormat(ImAxis_Y1, style.y_format);
	if (style.y_bottom > 0) {
		static const double powers[] = {1, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8};
		ImPlot::SetupAxisScale(ImAxis_Y1, ImPlotScale_Log10);
		ImPlot::SetupAxisTicks(ImAxis_Y1, powers, 9);
	} else { /* at most 5 steps of 1, 2, 2.5 or 5 */
		double unit = std::pow(10, std::floor(std::log10(style.y_top))) / 10;
		levels.clear();
		for (double factor : {1., 2., 2.5, 5., 10., 20., 25., 50.})
			if (levels.empty() && style.y_top / (unit * factor) < 5.01)
				for (double y = 0; y <= style.y_top * 1.001; y += unit * factor)
					levels.push_back(y);
		ImPlot::SetupAxisTicks(ImAxis_Y1, levels.data(), levels.size());
	}
	ImPlot::SetupAxisLimits(ImAxis_Y1, style.y_bottom, style.y_top, ImPlotCond_Always);
	ImPlot::SetupFinish();
	return true;
}

/* Dashed line where a new run starts. */
static void mark_runs(const View &view)
{
	ImDrawList *draw = ImPlot::GetPlotDrawList();
	ImVec2 at = ImPlot::GetPlotPos(), size = ImPlot::GetPlotSize();

	for (size_t run = 2; run < run_starts.size(); run++) {
		if (run_starts[run] <= view.left || run_starts[run] >= view.right)
			continue;
		float x = at.x + size.x * (run_starts[run] - view.left) / (view.right - view.left);
		for (float y = at.y; y < at.y + size.y; y += 8)
			draw->AddLine(ImVec2(x, y), ImVec2(x, std::min(y + 4, at.y + size.y)), kFaint);
	}
}

static void name_runs(const View &view)
{
	ImVec2 at = ImPlot::GetPlotPos(), size = ImPlot::GetPlotSize();

	ImPlot::PushPlotClipRect();
	for (size_t run = 1; run < run_starts.size(); run++) {
		double end = run + 1 < run_starts.size() ? run_starts[run + 1] : view.right;
		double start = std::max(run_starts[run], view.left);
		std::string name = run_names[run].substr(0, run_names[run].rfind("-consumer"));
		float left = at.x + size.x * (start - view.left) / (view.right - view.left);
		float room = size.x * (end - start) / (view.right - view.left);

		if (end > start && room > text_width(font_regular, 14, name) + 10)
			ImPlot::GetPlotDrawList()->AddText(font_regular, 14, ImVec2(left + 5, at.y + 2), kMuted,
							   name.c_str());
	}
	ImPlot::PopPlotClipRect();
}

/* Highest value on screen, rounded up. Eased, so that the axis glides. */
static double smooth_top(double wanted)
{
	static double top;
	double unit = wanted > 0 ? std::pow(10, std::floor(std::log10(wanted))) : 1;
	double target = wanted <= 0 ? 1 : std::ceil(wanted * 1.08 / unit * 2) / 2 * unit;

	top = top <= 0 ? target : top + (target - top) * 0.22;
	return top;
}

static double highest(Value value, const View &view)
{
	double top = 0;
	for (const Sample &s : samples)
		if (s.time >= view.left - 1 && s.time <= view.right + 1)
			top = std::max(top, value(s));
	return top;
}

static void area_chart(const char *id, Value value, ImU32 color, const View &view)
{
	std::vector<double> xs, ys;

	for (size_t run = 0; run < run_names.size(); run++) {
		line_points(value, run, view, xs, ys);
		if (xs.empty() || xs.back() < view.left || *std::max_element(ys.begin(), ys.end()) <= 0)
			continue;
		ImPlot::SetNextFillStyle(ImGui::ColorConvertU32ToFloat4(color), 0.16f);
		ImPlot::PlotShaded(id, xs.data(), ys.data(), xs.size(), 0);
		ImPlot::SetNextLineStyle(ImGui::ColorConvertU32ToFloat4(color), 2.4f);
		ImPlot::PlotLine(id, xs.data(), ys.data(), xs.size());
		if (run + 1 == run_names.size()) {
			ImVec2 end = ImPlot::PlotToPixels(xs.back(), ys.back());
			ImPlot::GetPlotDrawList()->AddCircleFilled(end, 8, with_alpha(color, 0.25));
			ImPlot::GetPlotDrawList()->AddCircleFilled(end, 4, color);
		}
	}
	mark_runs(view);
}

/*
 * Message age goes from microseconds to seconds, so the axis is logarithmic. The
 * last value of each run is written beside its line.
 */
static void age_chart(Value value, const View &view)
{
	ImDrawList *draw = ImPlot::GetPlotDrawList();
	ImVec2 at = ImPlot::GetPlotPos(), size = ImPlot::GetPlotSize();
	std::vector<double> xs, ys;

	mark_runs(view);
	for (size_t run = 0; run < run_names.size(); run++) {
		line_points(value, run, view, xs, ys);
		while (!ys.empty() && ys.back() <= 0) { /* a second without messages */
			xs.pop_back();
			ys.pop_back();
		}
		if (xs.empty() || xs.back() < view.left)
			continue;
		ImPlot::SetNextLineStyle(ImGui::ColorConvertU32ToFloat4(kOrange), 2.4f);
		ImPlot::PlotLine("age", xs.data(), ys.data(), xs.size());

		ImVec2 end = ImPlot::PlotToPixels(xs.back(), ys.back());
		std::string text = duration(ys.back());
		float left = std::min(end.x + 8, at.x + size.x - text_width(font_bold, 16, text));
		float top = end.y - 10;
		if (end.x + 8 > left) /* no room beside it: above, or below at the top */
			top = end.y - 28 > at.y ? end.y - 28 : end.y + 10;
		draw->AddCircleFilled(end, 4, kOrange);
		draw->AddText(font_bold, 16, ImVec2(left, top), kText, text.c_str());
	}
}

static ImU32 call_color(const std::string &name)
{
	if (name == "fsync")
		return kViolet;
	if (name == "write" || name == "writev")
		return kGreen;
	if (name == "recvfrom" || name == "readv" || name == "read")
		return kBlue;
	if (name == "futex")
		return kOrange;
	if (name == "sendto")
		return kYellow;
	return kMuted;
}

/* p99 of the calls that take the most time, each in its own color. */
static void call_latency_chart(const std::vector<std::string> &names, const View &view)
{
	ImDrawList *draw = ImPlot::GetPlotDrawList();

	for (const std::string &name : names) {
		std::vector<double> xs, ys;
		int run = -1;
		auto flush = [&]() {
			if (xs.empty())
				return;
			ImPlot::SetNextLineStyle(ImGui::ColorConvertU32ToFloat4(call_color(name)), 2.4f);
			ImPlot::PlotLine(name.c_str(), xs.data(), ys.data(), xs.size());
			xs.clear();
			ys.clear();
		};
		for (const Sample &s : samples) {
			const Call *found = nullptr;
			if (s.time < view.left - 2)
				continue;
			for (const Call &call : s.call)
				if (call.name == name)
					found = &call;
			if (!found || s.run != run)
				flush();
			run = s.run;
			if (!found)
				continue;
			double value = std::max(found->p99, 0.2);
			if (s.time > view.right) {
				if (!xs.empty()) {
					double part = (view.right - xs.back()) / (s.time - xs.back());
					ys.push_back(ys.back() * std::pow(value / ys.back(), part));
					xs.push_back(view.right);
				}
				break;
			}
			xs.push_back(s.time);
			ys.push_back(value);
		}
		flush();
	}
	mark_runs(view);

	/* Legend inside the plot, top left */
	ImVec2 at = ImPlot::GetPlotPos();
	float x = at.x + 10;
	for (const std::string &name : names) {
		draw->AddCircleFilled(ImVec2(x + 4, at.y + 13), 4, call_color(name));
		draw->AddText(font_regular, 15, ImVec2(x + 13, at.y + 4), kText, name.c_str());
		x += text_width(font_regular, 15, name) + 30;
	}
}

/* Share of each second spent running, waiting for a CPU and blocked, stacked to 100%. */
static void state_chart(const View &view)
{
	static const Value parts[3] = {
		[](const Sample &s) { return s.running; },
		[](const Sample &s) { return s.runnable; },
		[](const Sample &s) { return s.blocked; },
	};
	const ImU32 colors[3] = {kGreen, kRed, kSlate};

	for (size_t run = 0; run < run_names.size(); run++) {
		std::vector<double> xs, edges[4], values;
		for (int i = 0; i < 3; i++) {
			line_points(parts[i], run, view, xs, values);
			if (xs.empty())
				break;
			xs.insert(xs.begin(), xs.front() - 1); /* the first sample covers a second too */
			values.insert(values.begin(), values.front());
			if (i == 0)
				edges[0].assign(xs.size(), 0);
			for (size_t k = 0; k < xs.size(); k++)
				edges[i + 1].push_back(edges[i][k] + values[k]);
		}
		if (xs.empty())
			continue;
		for (int i = 1; i <= 3; i++)
			for (size_t k = 0; k < xs.size(); k++)
				edges[i][k] *= edges[3][k] > 0 && i < 3 ? 100 / edges[3][k] : 1;
		std::fill(edges[3].begin(), edges[3].end(), 100);
		for (int i = 2; i >= 0; i--) {
			ImPlot::SetNextFillStyle(ImGui::ColorConvertU32ToFloat4(colors[i]), 1);
			ImPlot::PlotShaded("state", xs.data(), edges[i].data(), edges[i + 1].data(), xs.size());
		}
	}
	mark_runs(view);
}

/* Dark to bright, evenly spaced for the eye ("inferno"). */
static ImU32 heat_color(double heat)
{
	static const unsigned char stops[9][3] = {{20, 14, 45},	  {50, 10, 94},	  {94, 18, 110},
						  {139, 34, 106}, {183, 55, 84},  {221, 81, 58},
						  {243, 120, 25}, {252, 165, 10}, {246, 215, 70}};
	double at = std::clamp(heat, 0.0, 1.0) * 8;
	int i = std::min((int)at, 7), c[3];

	for (int k = 0; k < 3; k++)
		c[k] = stops[i][k] + (at - i) * (stops[i + 1][k] - stops[i][k]);
	return IM_COL32(c[0], c[1], c[2], 255);
}

static constexpr double kHeatBottom = 0.25, kHeatTop = 1e5; /* us */

/* Where an observer bucket starts, in us. It has 4 buckets for each power of two. */
static double bucket_start(int bucket)
{
	if (bucket < 4)
		return bucket / 1e3;
	return std::ldexp(4 + bucket % 4, bucket / 4 - 1) / 1e3;
}

/* Calls of one second, as rows: from and to which duration, and how many. */
struct Row {
	double from, to, count;
};

static std::vector<Row> heat_rows(const Sample &s)
{
	std::vector<Row> rows;

	if (s.fine.empty()) { /* older recordings have only the 5 wide buckets */
		static const double edges[kBuckets + 1] = {kHeatBottom, 1e1, 1e2, 1e3, 1e4, kHeatTop};
		for (int b = 0; b < kBuckets; b++)
			if (s.buckets[b] > 0)
				rows.push_back({edges[b], edges[b + 1], s.buckets[b]});
		return rows;
	}
	for (const auto &[bucket, count] : s.fine) { /* two buckets in each row */
		double from = std::clamp(bucket_start(bucket & ~1), kHeatBottom, kHeatTop * 0.8);
		double to = std::clamp(bucket_start((bucket & ~1) + 2), kHeatBottom * 1.2, kHeatTop);
		if (!rows.empty() && rows.back().from == from)
			rows.back().count += count;
		else
			rows.push_back({from, to, count});
	}
	return rows;
}

static double most_calls(const View &view)
{
	double most = 1;
	for (const Sample &s : samples)
		if (s.time >= view.left)
			for (const Row &row : heat_rows(s))
				most = std::max(most, row.count);
	return most;
}

/* Logarithmic, so that a single slow call is still visible. */
static double heat_of(double count, double most)
{
	return 0.12 + 0.88 * std::log1p(count) / std::log1p(most);
}

static void heat_map(const View &view)
{
	ImDrawList *draw = ImPlot::GetPlotDrawList();
	ImVec2 at = ImPlot::GetPlotPos(), size = ImPlot::GetPlotSize();
	double most = most_calls(view);

	ImPlot::PushPlotClipRect();
	draw->AddRectFilled(at, ImVec2(at.x + size.x, at.y + size.y), IM_COL32(9, 8, 20, 255));
	draw->Flags &= ~ImDrawListFlags_AntiAliasedFill; /* cells touch each other exactly */
	for (const Sample &s : samples) {
		if (s.time < view.left || s.time - 1 > view.right)
			continue;
		for (const Row &row : heat_rows(s)) {
			ImVec2 low = ImPlot::PlotToPixels(s.time - 1, row.from);
			ImVec2 high = ImPlot::PlotToPixels(s.time, row.to);
			draw->AddRectFilled(ImVec2(std::round(low.x), std::round(high.y)),
					    ImVec2(std::round(high.x), std::round(low.y)),
					    heat_color(heat_of(row.count, most)));
		}
	}
	draw->Flags |= ImDrawListFlags_AntiAliasedFill;
	ImPlot::PopPlotClipRect();
	mark_runs(view);
}

/* Color bar: how many calls a color stands for. */
static void heat_legend(ImVec2 right_top, double most)
{
	ImDrawList *draw = ImGui::GetWindowDrawList();
	std::string high = thousands(most) + " calls", low = "1";
	const int width = 90;
	float x = right_top.x - text_width(font_regular, 15, high);

	text_at(ImVec2(x, right_top.y), font_regular, 15, kMuted, high);
	x -= width + 8;
	for (int i = 0; i < width; i++) {
		double count = std::expm1(std::log(2) + (std::log1p(most) - std::log(2)) * i / (width - 1));
		draw->AddRectFilled(ImVec2(x + i, right_top.y + 5), ImVec2(x + i + 1, right_top.y + 15),
				    heat_color(heat_of(count, most)));
	}
	text_at(ImVec2(x - 8 - text_width(font_regular, 15, low), right_top.y), font_regular, 15, kMuted, low);
}

static void call_table(ImVec2 at, ImVec2 size, const Sample &s)
{
	ImDrawList *draw = ImGui::GetWindowDrawList();
	const float right[4] = {size.x * 0.46f, size.x * 0.63f, size.x * 0.81f, size.x - 20};
	const char *heads[4] = {"calls", "p50", "p99", "max"};
	const std::string note = "bar = share of the time";
	double all = 0;

	card(at, size);
	text_at(ImVec2(at.x + 18, at.y + 13), font_bold, 18, kText, "Top system calls");
	text_at(ImVec2(at.x + size.x - 18 - text_width(font_regular, 15, note), at.y + 15), font_regular, 15,
		kMuted, note);
	if (s.call.empty()) {
		text_at(ImVec2(at.x + 18, at.y + 50), font_regular, 16, kMuted,
			"No system calls in this second");
		return;
	}
	for (int i = 0; i < 4; i++)
		text_at(ImVec2(at.x + right[i] - text_width(font_regular, 15, heads[i]), at.y + 46),
			font_regular, 15, kMuted, heads[i]);
	for (const Call &call : s.call)
		all += call.count * call.p50;

	float step = (size.y - 84) / 5;
	for (size_t i = 0; i < std::min<size_t>(5, s.call.size()); i++) {
		const Call &call = s.call[i];
		const std::string cells[4] = {thousands(call.count), duration(call.p50), duration(call.p99),
					      duration(call.max)};
		float y = at.y + 72 + i * step, width = size.x - 38;
		float share = all > 0 ? call.count * call.p50 / all : 0;

		draw->AddRectFilled(ImVec2(at.x + 18, y + 26), ImVec2(at.x + 18 + width, y + 30),
				    IM_COL32(32, 39, 52, 255), 2);
		draw->AddRectFilled(ImVec2(at.x + 18, y + 26),
				    ImVec2(at.x + 18 + std::max(3.f, width * share), y + 30),
				    call_color(call.name), 2);
		text_at(ImVec2(at.x + 18, y + 2), font_bold, 17, kText, call.name);
		for (int k = 0; k < 4; k++)
			text_at(ImVec2(at.x + right[k] - text_width(font_regular, 17, cells[k]), y + 2),
				font_regular, 17, kText, cells[k]);
	}
}

static void state_legend(ImVec2 right_top, const Sample &s)
{
	double all = std::max(1.0, s.running + s.blocked + s.runnable);
	const struct {
		const char *name;
		double share;
		ImU32 color;
	} items[] = {{"blocked", s.blocked / all, IM_COL32(88, 104, 133, 255)},
		     {"wait for CPU", s.runnable / all, kRed},
		     {"running", s.running / all, kGreen}};
	float x = right_top.x;

	for (const auto &item : items) {
		double percent = 100 * item.share;
		std::string text = std::string(item.name) + " " +
				   format(percent > 0 && percent < 1 ? "%.1f" : "%.0f", percent, "%");
		x -= text_width(font_regular, 15, text);
		text_at(ImVec2(x, right_top.y), font_regular, 15, kMuted, text);
		x -= 14;
		ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(x, right_top.y + 5),
							  ImVec2(x + 9, right_top.y + 14), item.color, 3);
		x -= 14;
	}
}

/* What the process is doing, in words. */
static std::string describe(const Sample &s)
{
	double all = s.running + s.blocked + s.runnable;

	if (samples.empty())
		return "waiting for the first second of data";
	if (s.calls == 0 && s.blocked >= 0.99 * all) {
		int seconds = 0;
		for (auto past = samples.rbegin(); past != samples.rend() && past->run == s.run &&
						   past->calls == 0 && past->running < 0.01 * all; ++past)
			seconds++;
		return "Asleep for " + std::to_string(seconds) + " s, waiting for data from the producer";
	}
	if (s.running >= 0.9 * all)
		return "Computing the whole time";
	if (s.blocked >= 0.5 * all && !s.call.empty())
		return "Mostly waiting for " + s.call[0].name;
	return "";
}

static void draw_dashboard(double now, bool live, bool connected)
{
	static const Sample nothing;
	const Sample &s = samples.empty() ? nothing : samples.back();
	const ImVec2 screen = ImGui::GetIO().DisplaySize;
	const float edge = 22, gap = 14;
	/* One second behind, so there is always a next point to move towards. */
	const double right = now - 1, span = std::clamp(now + 1, 16.0, 60.0);
	View view = {right - span, right};

	ImGui::SetNextWindowPos(ImVec2(0, 0));
	ImGui::SetNextWindowSize(screen);
	ImGui::Begin("dashboard", nullptr,
		     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
			     ImGuiWindowFlags_NoBringToFrontOnFocus);
	ImDrawList *draw = ImGui::GetWindowDrawList();

	/* Header */
	text_at(ImVec2(edge, 17), font_bold, 26, kText, "eBPF Observer");
	float x = edge + text_width(font_bold, 26, "eBPF Observer") + 18;
	const std::string state = !live ? "REPLAY" : connected ? "LIVE" : "ENDED";
	ImU32 color = !live ? kOrange : connected ? kGreen : kMuted;
	float width = text_width(font_bold, 14, state) + 34;
	draw->AddRectFilled(ImVec2(x, 21), ImVec2(x + width, 45), with_alpha(color, 0.16), 12);
	draw->AddCircleFilled(ImVec2(x + 14, 33), 4,
			      with_alpha(color, live && connected ? 0.65 + 0.35 * std::sin(now * 4) : 1));
	text_at(ImVec2(x + 23, 25), font_bold, 14, color, state);
	text_at(ImVec2(x + width + 16, 22), font_regular, 19, kText, describe(s));
	std::string about = run_names.back();
	if (s.pid)
		about += (about.empty() ? "PID " : "   PID ") + std::to_string(s.pid);
	text_at(ImVec2(screen.x - edge - text_width(font_regular, 18, about), 23), font_regular, 18, kMuted, about);

	/* Main numbers */
	const Value calls = [](const Sample &s) { return s.calls; };
	const Value age = [](const Sample &s) { return s.age_p50; };
	const Value slowest = [](const Sample &s) { return s.call.empty() ? 0 : s.call[0].p99; };
	float top = 62, kpi_width = (screen.x - 2 * edge - 4 * gap) / 5;
	const ImVec2 kpi_size(kpi_width, 104);
	auto place = [&](int i) { return ImVec2(edge + i * (kpi_width + gap), top); };
	kpi(place(0), kpi_size, "System calls / s", thousands(s.calls), calls, kBlue, view);
	kpi(place(1), kpi_size, s.call.empty() ? "Top call p99" : s.call[0].name + " p99", duration(slowest(s)),
	    slowest, kViolet, view);
	kpi(place(2), kpi_size, "CPU usage", format("%.1f", s.cpu, "%"), [](const Sample &s) { return s.cpu; },
	    kGreen, view);
	kpi(place(3), kpi_size, "Wait for a CPU p99", duration(s.wait_p99),
	    [](const Sample &s) { return s.wait_p99; }, kRed, view);
	kpi(place(4), kpi_size, "Message age p50", duration(s.age_p50), age, kOrange, view);

	/* Charts: 2 rows of 3 */
	top += kpi_size.y + gap;
	const ImVec2 size((screen.x - 2 * edge - 2 * gap) / 3, (screen.y - top - edge - gap) / 2);
	auto cell = [&](int column, int row) {
		return ImVec2(edge + column * (size.x + gap), top + row * (size.y + gap));
	};

	if (begin_chart("System calls per second", nullptr, cell(0, 0), size, view,
			{count_tick, smooth_top(1.12 * highest(calls, view)), 0})) {
		area_chart("calls", calls, kBlue, view);
		name_runs(view);
		ImPlot::EndPlot();
	}

	std::map<std::string, double> time;
	std::vector<std::pair<double, std::string>> longest;
	for (const Sample &past : samples)
		for (const Call &call : past.call)
			if (past.time >= view.left)
				time[call.name] += call.count * call.p50;
	for (const auto &[name, total] : time)
		longest.emplace_back(-total, name);
	std::sort(longest.begin(), longest.end());
	std::vector<std::string> names;
	for (size_t i = 0; i < std::min<size_t>(4, longest.size()); i++)
		names.push_back(longest[i].second);
	std::sort(names.begin(), names.end()); /* keep the legend still */
	if (begin_chart("Slowest 1% of calls", "p99, log scale", cell(1, 0), size, view,
			{duration_tick, 1e5, 1})) {
		call_latency_chart(names, view);
		ImPlot::EndPlot();
	}

	double oldest = highest(age, view);
	if (begin_chart("Message age on arrival", oldest > 0 ? "p50, log scale" : "not measured for this run",
			cell(2, 0), size, view, {duration_tick, oldest > 1e7 ? 1e8 : 1e7, 10})) {
		age_chart(age, view);
		ImPlot::EndPlot();
	}

	if (begin_chart("Where the time goes", nullptr, cell(0, 1), size, view, {percent_tick, 100, 0})) {
		state_chart(view);
		ImPlot::EndPlot();
	}
	state_legend(ImVec2(cell(0, 1).x + size.x - 18, cell(0, 1).y + 15), s);

	if (begin_chart("How long the calls took", nullptr, cell(1, 1), size, view,
			{duration_tick, kHeatTop, kHeatBottom})) {
		heat_map(view);
		ImPlot::EndPlot();
	}
	heat_legend(ImVec2(cell(1, 1).x + size.x - 18, cell(1, 1).y + 15), most_calls(view));
	call_table(cell(2, 1), size, s);
	ImGui::End();
}

/* ------------------------------------------------------------------ setup */

static void set_style()
{
	ImGuiIO &io = ImGui::GetIO();
	/* Ubuntu on WSL, Debian and Ubuntu, Fedora, Arch; otherwise the built-in font. */
	static const char *const fonts[][2] = {
		{"/mnt/c/Windows/Fonts/segoeui.ttf", "/mnt/c/Windows/Fonts/seguisb.ttf"},
		{"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
		 "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"},
		{"/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
		 "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans-Bold.ttf"},
		{"/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf"},
	};

	io.IniFilename = nullptr;
	for (const auto &[regular, bold] : fonts) {
		if (font_regular || access(regular, R_OK) || access(bold, R_OK))
			continue;
		font_regular = io.Fonts->AddFontFromFileTTF(regular, 18);
		font_bold = io.Fonts->AddFontFromFileTTF(bold, 18);
	}
	if (!font_regular || !font_bold)
		font_regular = font_bold = io.Fonts->AddFontDefault();

	ImGuiStyle &style = ImGui::GetStyle();
	style.WindowPadding = ImVec2(0, 0);
	style.WindowBorderSize = 0;
	style.FontSizeBase = 15;
	style.Colors[ImGuiCol_WindowBg] = ImGui::ColorConvertU32ToFloat4(kBackground);

	ImPlotStyle &plot = ImPlot::GetStyle();
	plot.PlotPadding = ImVec2(8, 8);
	plot.LabelPadding = ImVec2(8, 6);
	plot.PlotBorderSize = 0;
	plot.MinorAlpha = 1;
	plot.Colors[ImPlotCol_PlotBg] = ImVec4(0, 0, 0, 0);
	plot.Colors[ImPlotCol_FrameBg] = ImVec4(0, 0, 0, 0);
	plot.Colors[ImPlotCol_AxisBg] = ImVec4(0, 0, 0, 0);
	plot.Colors[ImPlotCol_AxisText] = ImGui::ColorConvertU32ToFloat4(kMuted);
	plot.Colors[ImPlotCol_AxisGrid] = ImVec4(1, 1, 1, 0.07f);
}

static void save_picture(const char *path, int width, int height)
{
	std::vector<unsigned char> pixels(width * height * 4);
	FILE *out = fopen(path, "wb");

	if (!out)
		return;
	glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
	fprintf(out, "P6 %d %d 255\n", width, height);
	for (int y = height - 1; y >= 0; y--)
		for (int x = 0; x < width; x++)
			fwrite(&pixels[(y * width + x) * 4], 1, 3, out);
	fclose(out);
}

int main(int argc, char **argv)
{
	const char *picture = nullptr;
	double picture_time = 0;
	std::vector<std::string> replay;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--shot") && i + 2 < argc) {
			picture = argv[++i];
			picture_time = atof(argv[++i]);
			continue;
		}
		std::ifstream file(argv[i]);
		std::string line, name = argv[i];
		if (!file) {
			perror(argv[i]);
			return 1;
		}
		name = name.substr(name.rfind('/') + 1);
		replay.push_back("{\"label\":\"" + name.substr(0, name.rfind('.')) + "\"}");
		while (std::getline(file, line))
			replay.push_back(line);
	}

	/* WSL draws on the CPU by default. Use the graphics card instead. */
	if (!access("/dev/dxg", F_OK))
		setenv("GALLIUM_DRIVER", "d3d12", 0);
	glfwSetErrorCallback([](int, const char *text) { fprintf(stderr, "GLFW: %s\n", text); });
	glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_X11); /* also under Wayland: it draws the title bar */
	if (!glfwInit())
		return 1;
	glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
	glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
	glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
	glfwWindowHint(GLFW_VISIBLE, picture ? GLFW_FALSE : GLFW_TRUE);
	GLFWwindow *window = glfwCreateWindow(1500, 860, "eBPF Observer", nullptr, nullptr);
	if (!window)
		return 1;
	glfwMakeContextCurrent(window);
	glfwSwapInterval(0);

	ImGui::CreateContext();
	ImPlot::CreateContext();
	set_style();
	ImGui_ImplGlfw_InitForOpenGL(window, true);
	ImGui_ImplOpenGL3_Init("#version 330");
	fprintf(stderr, "Drawing with: %s\n", (const char *)glGetString(GL_RENDERER));

	bool live = replay.empty(), connected = true;
	double start = glfwGetTime(), next_frame = start, next_line = 1;
	size_t replayed = 0;
	for (long frame = 0; !glfwWindowShouldClose(window); frame++) {
		double now = picture ? frame / kFramesPerSecond : glfwGetTime() - start;

		if (live && connected)
			connected = read_input(now);
		while (replayed < replay.size() && now >= next_line) {
			add_line(replay[replayed++], now);
			next_line += 1;
		}

		bool ended = live ? !connected : replayed == replay.size();
		if (ended && !samples.empty())
			now = std::min(now, samples.back().time + 1);

		int width, height;
		glfwGetFramebufferSize(window, &width, &height);
		ImGui_ImplOpenGL3_NewFrame();
		ImGui_ImplGlfw_NewFrame();
		ImGui::NewFrame();
		draw_dashboard(now, live, connected);
		ImGui::Render();
		glViewport(0, 0, width, height);
		glClearColor(0.043f, 0.055f, 0.078f, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
		if (picture && frame / kFramesPerSecond >= picture_time) {
			save_picture(picture, width, height);
			break;
		}
		glfwSwapBuffers(window);
		glfwPollEvents();
		if (picture)
			continue;
		next_frame = std::max(next_frame + 1 / kFramesPerSecond, glfwGetTime() - 0.1);
		for (double left; (left = next_frame - glfwGetTime()) > 0;)
			glfwWaitEventsTimeout(left);
	}

	ImGui_ImplOpenGL3_Shutdown();
	ImGui_ImplGlfw_Shutdown();
	ImPlot::DestroyContext();
	ImGui::DestroyContext();
	glfwTerminate();
	return 0;
}
