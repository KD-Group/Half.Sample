#include "estimate.hpp"
#include "../constant.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <random>

namespace Estimate {
namespace {
using Traces = std::vector<ChargeTrace>;
const double inf = std::numeric_limits<double>::infinity();

struct Window {
    Traces samples;
    EstimatedResult fit;
    Vector offsets, slopes, start;
    double score = inf;
    double bias = 0;
    double coverage = 0;
};

// Rebase each trace separately: dropping two readings does not mean the same
// elapsed time on two cycles. Only the display coefficient needs translating.
Window candidate(const Traces& raw, int skip, double fraction, double noise) {
    Window w;
    for (const auto& trace : raw) {
        const auto& t = trace.time_us;
        const std::size_t last = std::ceil(t.size() * fraction);
        const std::size_t first = skip == 2 ? std::max<std::size_t>(2, t.size() / 20) : skip;
        if (last < first + 5) return w;
        w.samples.emplace_back();
        auto& s = w.samples.back();
        w.start.push_back(t[first]);
        s.baseline = trace.baseline;
        for (std::size_t i = first; i < last; ++i) {
            s.time_us.push_back(t[i] - t[first]);
            s.voltage.push_back(trace.voltage[i]);
        }
        w.coverage += (t[last - 1] - t[first]) / t.back() / raw.size();
    }
    if (!fit_charge(w.samples, w.fit) ||
        !evaluate_charge(w.samples, w.fit.tau, w.fit, true, &w.offsets, &w.slopes)) return w;
    double predicted = 0;
    w.fit.w = 0;
    for (std::size_t j = 0; j < raw.size(); ++j) {
        const double tau = w.fit.tau;
        const auto& t = raw[j].time_us;
        const double a = w.slopes[j] * std::exp(w.start[j] / tau);
        if (!std::isfinite(a) || w.offsets[j] + a < -3 * noise) return w;
        w.fit.w += a / raw.size();
        const std::size_t tail = std::max<std::size_t>(2, t.size() / 5);
        for (std::size_t i = t.size() - tail; i < t.size(); ++i) {
            double e = raw[j].voltage[i] - w.offsets[j] - a * std::exp(-t[i] / tau);
            predicted += e * e / (tail * raw.size());
            w.bias += e / (tail * raw.size());
        }
    }
    w.score = std::sqrt(w.fit.loss) + .45 * std::sqrt(predicted) +
              (1 - w.coverage) * (noise + std::sqrt(w.fit.loss) + 1e-9);
    return w;
}

double median(Vector& values) {
    if (values.empty()) return 0;
    auto middle = values.begin() + values.size() / 2;
    std::nth_element(values.begin(), middle, values.end());
    return *middle;
}

// Circular moving blocks preserve local correlation, including baseline
// noise shared by the whole charge. Draw on the original time grid.
struct Blocks {
    Vector residual, baseline;
    std::size_t width = 1;
    Vector gradient, plateau;
};

double mean(const Vector& y) {
    return y.empty() ? 0 : std::accumulate(y.begin(), y.end(), 0.0) / y.size();
}

std::size_t block_length(const Vector& v) {
    if (v.size() < 4) return 1;
    double sq = 0, lag = 0;
    for (std::size_t i = 1; i < v.size(); ++i) {
        lag += v[i] * v[i - 1];
        sq += v[i - 1] * v[i - 1];
    }
    double rho = sq > 0 ? std::max(0., std::min(.9, lag / sq)) : 0;
    return std::min<std::size_t>(v.size() / 3, std::ceil((1 + rho) / (1 - rho)));
}

// Profile out the two linear coefficients per cycle. The gradient below
// is dV/d(log tau) orthogonal to {1, exp(-t/tau)}. This gives a fast
// one-step refit per draw; the nonlinear profile is evaluated separately.
void uncertainty(const Window& win, Quality& q) {
    const auto& traces = win.samples;
    const double tau = win.fit.tau;
    const auto k = traces.size();
    std::size_t n = 0;
    std::vector<Blocks> blocks(k);
    double info = 0, coupling = 0, lo = inf, hi = inf;
    bool baseline_known = true;
    for (std::size_t j = 0; j < k; ++j) {
        const auto& trace = traces[j];
        const auto& t = trace.time_us;
        n += t.size();
        auto& b = blocks[j];
        b.baseline = trace.baseline;
        baseline_known &= b.baseline.size() >= 2;
        double base = mean(b.baseline);
        for (double& y : b.baseline) y -= base;
        hi = std::min(hi, t.back() / -std::log1p(-.05));
        Vector x;
        for (std::size_t i = 0; i < t.size(); ++i) {
            if (i) lo = std::min(lo, (t[i] - t[i - 1]) / 32);
            x.push_back(std::exp(-t[i] / tau));
            b.residual.push_back(trace.voltage[i] - win.offsets[j] - win.slopes[j] * x.back());
            b.gradient.push_back(win.slopes[j] * x.back() * (t[i] / tau));
        }
        b.width = block_length(b.residual);
        const double mx = mean(x), mg = mean(b.gradient);
        double xx = 0, xg = 0;
        for (std::size_t i = 0; i < t.size(); ++i) {
            xx += (x[i] - mx) * (x[i] - mx);
            xg += (x[i] - mx) * b.gradient[i];
        }
        const double slope = xg / xx, intercept = mg - mx * slope;
        coupling += intercept / k;
        for (std::size_t i = 0; i < t.size(); ++i) {
            b.plateau.push_back(1.0 / t.size() - mx * (x[i] - mx) / xx);
            b.gradient[i] -= intercept + x[i] * slope;
            info += b.gradient[i] * b.gradient[i] / t.size() / k;
        }
    }
    lo = std::max(lo, Constant::MinTauValue / 10);
    if (!(info > 0)) return;
    std::mt19937 rng(31017);
    Vector shifts, volts;
    const int trials = 1000;
    for (int draw = 0; draw < trials; ++draw) {
        double score = 0, dv = 0;
        for (const auto& block : blocks) {
            const auto count = block.residual.size();
            const auto count0 = block.baseline.size();
            const auto width0 = block_length(block.baseline);
            std::size_t pos = 0;
            for (std::size_t i = 0; i < count0; ++i) {
                if (i % width0 == 0) pos = rng() % count0;
                dv -= block.baseline[pos++ % count0] / count0 / k;
            }
            for (std::size_t i = 0; i < count; ++i) {
                if (i % block.width == 0) pos = rng() % count;
                const double e = block.residual[pos++ % count];
                score += e * block.gradient[i] / count / k;
                dv += e * block.plateau[i] / k;
            }
        }
        shifts.push_back(score / info);
        volts.push_back(dv - coupling * shifts.back());
    }
    std::sort(shifts.begin(), shifts.end());
    std::sort(volts.begin(), volts.end());

    const int low = trials / 40, high = trials - low - 1;
    const double limit = win.fit.loss * (1 + 5.991 / (n - 2. * k - 1)) + 1e-24;
    q.fit_v_inf_low = win.fit.b + std::min(-1e-10, volts[low]);
    q.fit_v_inf_high = win.fit.b + std::max(1e-10, volts[high]);
    // Profile the mean net plateau too: the extra loss for moving the
    // mean by dv and re-optimizing all slopes and offsets is dv^2/inverse.
    auto inside = [&](double t) {
        EstimatedResult fit;
        double inverse = 0;
        if (!evaluate_charge(traces, t, fit, false, nullptr, nullptr, &inverse) || fit.loss > limit)
            return false;
        double radius = std::sqrt((limit - fit.loss) * inverse);
        q.fit_v_inf_low = std::min(q.fit_v_inf_low, fit.b - radius);
        q.fit_v_inf_high = std::max(q.fit_v_inf_high, fit.b + radius);
        return true;
    };
    inside(tau);
    for (int side : {-1, 1}) {
        const bool left = side < 0;
        double bound = left ? lo : hi;
        double edge = tau;
        double step = 1e-5;
        while (edge != bound) {
            double probe = left ? std::max(bound, edge / (1 + step)) : std::min(bound, edge * (1 + step));
            if (!inside(probe)) {
                for (int i = 0; i < 24; ++i) {
                    double mid = (edge + probe) / 2;
                    if (inside(mid)) edge = mid;
                    else probe = mid;
                }
                break;
            }
            edge = probe;
            step = std::min(.15, step * 2);
        }
        for (int i = 1; i < 12; ++i) inside(tau + (edge - tau) * i / 12);
        if (left) {
            double l = std::min(edge, tau * std::exp(std::min(-1e-9, shifts[low])));
            if (l > lo) q.tau_low = l;
        } else {
            double h = std::max(edge, tau * std::exp(std::max(1e-9, shifts[high])));
            if (h < hi) q.tau_high = h;
        }
    }
    if (q.tau_high > 0 && q.tau_low > 0)
        q.tau_uncertainty = std::max(q.tau_high - tau, tau - q.tau_low) / tau;
    if (q.tau_high > 0 && baseline_known) {
        q.v_inf_uncertainty = std::max(win.fit.b - q.fit_v_inf_low, q.fit_v_inf_high - win.fit.b);
    } else {
        q.fit_v_inf_high = -1;
        if (!baseline_known) q.fit_v_inf_low = -1;
    }
}

} // namespace

bool fit_adaptive(const Traces& raw, EstimatedResult& result) {
    result = EstimatedResult();
    result.quality.fit_cycles = static_cast<int>(raw.size());
    if (raw.empty()) return false;
    Vector differences;
    double rise = 0;
    for (const auto& s : raw) {
        if (s.time_us.size() != s.voltage.size() || s.time_us.size() < 5 || s.time_us.front() != 0)
            return false;
        for (std::size_t i = 0; i < s.voltage.size(); ++i) {
            if (!std::isfinite(s.voltage[i]) || !std::isfinite(s.time_us[i]) ||
                (i && s.time_us[i] <= s.time_us[i - 1])) return false;
            if (i >= 2)
                differences.push_back(std::abs(s.voltage[i] - 2 * s.voltage[i-1] + s.voltage[i-2]));
        }
        rise += (mean(Vector(s.voltage.end() - 2, s.voltage.end())) -
                 mean(Vector(s.voltage.begin(), s.voltage.begin() + 2))) / raw.size();
    }
    double noise = median(differences) / 1.652;

    // A delayed step can have a finite least-squares optimum even when
    // there is no acquired point between the two levels. Noise on either
    // plateau must not count as an observed transition.
    bool resolved = false;
    for (const auto& trace : raw) {
        const auto& y = trace.voltage;
        double jump = 0;
        std::size_t edge = 1;
        for (std::size_t i = 1; i < y.size(); ++i) {
            if (y[i] - y[i - 1] > jump) {
                edge = i;
                jump = y[i] - y[i - 1];
            }
        }
        if (!(jump > 1e-10)) continue;
        Vector before(y.begin(), y.begin() + edge), after(y.begin() + edge, y.end());
        double low = median(before), high = median(after);
        double margin = std::max(2. * noise, 1e-4 * jump);
        // Use robust levels around the jump, not extrema: one spike on
        // the plateau cannot manufacture curvature. A fast clean charge
        // still has a resolved point just after the first large increment.
        if (jump < 6 * noise || jump < .9 * (high - low) ||
            (y[edge] > low + margin && y[edge] < high - margin)) resolved = true;
    }
    if (!resolved) return false;
    Window best;
    Window full = candidate(raw, 0, 1., noise);
    const double scale = noise / std::sqrt(static_cast<double>(raw.size()));
    for (int skip : {0, 1, 2}) {
        Window anchor = skip ? candidate(raw, skip, 1., noise) : full;
        for (double fraction : {1., .9, .8}) {
            Window trial = fraction == 1 ? anchor : candidate(raw, skip, fraction, noise);
            if (!std::isfinite(trial.score)) continue;
            if (std::isfinite(anchor.score))
                trial.score += .2 * std::min(noise, std::abs(anchor.fit.b - trial.fit.b));
            if (trial.score < best.score) best = std::move(trial);
        }
    }
    if (!std::isfinite(best.score) || !has_curvature(best.samples, best.fit.loss)) {
        // A continuing slope without a resolvable bend benefits from a
        // longer pulse; a pure step or flat plateau does not.
        result.quality.needs_longer_window = rise > std::max(2 * scale, 1e-9) &&
            raw.front().voltage.back() - raw.front().voltage[1] > std::max(scale, 1e-9);
        return false;
    }
    result = best.fit;
    auto& q = result.quality;
    q.fit_cycles = static_cast<int>(raw.size());
    q.fit_start_us = best.start.front();
    q.fit_end_us = q.fit_start_us + best.samples.front().time_us.back();
    uncertainty(best, q);

    // Same start, progressively longer ends. Require consistent signed
    // prediction errors, not merely a difference between two noisy fits.
    Window early = candidate(best.samples, 0, .6, noise);
    Window middle = candidate(best.samples, 0, .8, noise);
    double tail_limit = std::max(.0001, 2. * scale /
        std::sqrt(std::max(2., best.samples.front().voltage.size() * .2)));
    if (std::isfinite(early.score) && std::isfinite(middle.score)) {
        q.window_bias = early.bias * middle.bias > 0 && std::abs(early.bias) > tail_limit &&
            std::abs(middle.bias) > tail_limit &&
            (std::abs(early.fit.tau - result.tau) > result.tau * .1 ||
             std::abs(early.fit.b - result.b) > .003);
    }
    q.window_bias |= std::abs(best.bias) > tail_limit;
    bool precise = q.tau_uncertainty >= 0 && q.tau_uncertainty <= .1 &&
                   q.v_inf_uncertainty >= 0 && q.v_inf_uncertainty <= .003;
    q.fit_quality = precise && !q.window_bias ? "ok" : "limited";
    q.needs_longer_window = q.fit_quality == "limited" &&
        (q.tau_high < 0 || (q.fit_end_us - q.fit_start_us) < 2. * result.tau || q.window_bias);
    return true;
}
} // namespace Estimate
