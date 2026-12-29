#include <cmath>
#include <algorithm>
#include <limits>
#include <Eigen/Dense>
#include "estimate.hpp"
#include "../constant.hpp"

namespace Estimate {

// Eliminate the linear coefficients separately for each measured charge.
// Equal weight per cycle, regardless of polling jitter or duty cycle.
bool evaluate_charge(const std::vector<ChargeTrace>& traces, double tau, EstimatedResult& fit,
                     bool check_direction, Vector* offsets, Vector* slopes, double* inverse) {
    if (inverse) *inverse = 0;
    fit = EstimatedResult();
    fit.tau = tau;
    for (const auto& trace : traces) {
        const std::size_t count = trace.time_us.size();
        double mx = 0, my = 0, xx = 0, xy = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const double x = std::exp(-trace.time_us[i] / tau);
            const double dx = x - mx, dy = trace.voltage[i] - my;
            mx += dx / (i + 1);
            my += dy / (i + 1);
            xx += dx * (x - mx);
            xy += dx * (trace.voltage[i] - my);
        }
        if (!(xx > 0)) return false;
        const double w = xy / xx;
        const double b = my - w * mx;
        if (check_direction && (!(w < 0) || !(b > 0))) return false;
        double sse = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const double residual = trace.voltage[i] - b - w * std::exp(-trace.time_us[i] / tau);
            sse += residual * residual;
        }
        if (offsets) offsets->push_back(b);
        if (slopes) slopes->push_back(w);
        if (inverse) *inverse += (1 + count * mx * mx / xx) / traces.size();
        fit.loss += sse / count;
        fit.w += w;
        fit.b += b;
    }
    fit.loss /= traces.size();
    fit.w /= traces.size();
    fit.b /= traces.size();
    return std::isfinite(fit.loss) && std::isfinite(fit.b) && std::isfinite(fit.w);
}

// Compare against an independent straight line per cycle, on exactly the
// same timestamps as the exponential. Only tau adds a shared parameter.
bool has_curvature(const std::vector<ChargeTrace>& traces, double exponential_loss) {
    double linear_loss = 0, step_loss = 0;
    std::size_t residual_dof = 0;
    for (const auto& trace : traces) {
        const auto& t = trace.time_us;
        const auto& y = trace.voltage;
        if (t.size() < 3 || y.size() != t.size()) return false;
        double mt = 0, my = 0, tt = 0, ty = 0;
        std::size_t edge = 1;
        for (std::size_t i = 0; i < t.size(); ++i) {
            if (i && y[i] - y[i - 1] > y[edge] - y[edge - 1]) edge = i;
            const double dt = t[i] - mt;
            mt += dt / (i + 1);
            my += (y[i] - my) / (i + 1);
            tt += dt * (t[i] - mt);
            ty += dt * (y[i] - my);
        }
        if (!(tt > 0)) return false;
        const double slope = ty / tt;
        // A delayed step beats a straight line too. Compare against two
        // constant levels split at the largest rise, on these same samples.
        double sse = 0, level = 0, step_sse = 0;
        for (std::size_t i = 0; i < t.size(); ++i) {
            const double residual = (y[i] - my) - slope * (t[i] - mt);
            sse += residual * residual;
            const double delta = y[i] - level;
            level += delta / (i < edge ? i + 1 : i - edge + 1);
            step_sse += delta * (y[i] - level);
        }
        linear_loss += sse / t.size();
        step_loss += step_sse / t.size();
        residual_dof += t.size() - 2;
    }
    // Engineering signal-to-noise check, not a confidence interval. Use
    // cycle-weighted losses just as in evaluate_charge.
    return residual_dof > 1 && std::isfinite(linear_loss) && step_loss / traces.size() > exponential_loss &&
           linear_loss / traces.size() > exponential_loss * (1 + 9. / (residual_dof - 1));
}

bool fit_charge(const std::vector<ChargeTrace>& traces, EstimatedResult& result) {
    if (traces.empty()) return false;
    double span = std::numeric_limits<double>::infinity();
    double spacing = span;
    for (const auto& trace : traces) {
        const auto& t = trace.time_us;
        if (t.size() < 3 || t.size() != trace.voltage.size() || t.front() != 0) return false;
        // Two distinct levels (including a delayed single step) have no
        // observed intermediate voltage from which to estimate curvature.
        const auto& y = trace.voltage;
        const auto limits = std::minmax_element(y.begin(), y.end());
        const double eps = 64 * std::numeric_limits<double>::epsilon() *
                           std::max({1.0, std::abs(*limits.first), std::abs(*limits.second)});
        if (std::none_of(y.begin(), y.end(), [&](double v) {
            return v > *limits.first + eps && v < *limits.second - eps;
        })) return false;
        for (std::size_t i = 1; i < t.size(); ++i) {
            if (!std::isfinite(t[i]) || t[i] <= t[i - 1]) return false;
            spacing = std::min(spacing, t[i] - t[i - 1]);
        }
        span = std::min(span, t.back());
    }

    // The old 5% evolution check gives a span-dependent *search* limit,
    // not a fixed 198 ms cutoff. Do not accept either constrained optimum.
    const double lo = std::log(std::max(Constant::MinTauValue / 10, spacing / 32.0));
    const double hi = std::log(span / -std::log1p(-0.05));
    if (!(hi > lo)) return false;
    auto objective = [&](double log_tau) {
        EstimatedResult trial;
        return evaluate_charge(traces, std::exp(log_tau), trial)
                   ? trial.loss : std::numeric_limits<double>::infinity();
    };
    // Bracket the best basin on a log grid before local refinement.
    const int cells = 48;
    const double step = (hi - lo) / cells;
    int best = 0;
    double loss = objective(lo);
    for (int i = 1; i <= cells; ++i) {
        double candidate = objective(lo + step * i);
        if (candidate < loss) {
            best = i;
            loss = candidate;
        }
    }
    double left = lo + step * std::max(0, best - 1);
    double right = lo + step * std::min(cells, best + 1);
    while (right - left > 1e-9) {
        const double a = (2 * left + right) / 3, b = (left + 2 * right) / 3;
        if (objective(a) < objective(b)) right = b;
        else left = a;
    }
    const double minimum = (left + right) / 2;
    EstimatedResult fit;
    if (minimum <= lo + 1e-8 || minimum >= hi - 1e-8 ||
        !evaluate_charge(traces, std::exp(minimum), fit, true) ||
        !(fit.loss < objective(lo) && fit.loss < objective(hi))) return false;
    result = fit;
    return true;
}


EstimatedResult::EstimatedResult(const Waveform& wave, double tau) : tau(tau), y(wave.values), interval(wave.interval) {
    calculate_para();
    calculate_loss();
};

void EstimatedResult::calculate_para() {
    int m = y->size();

    double sum_x = 0, sum_y = 0;
    double sum_xx = 0, sum_xy = 0;

    for (int i = 0; i < m; i++) {
        double vx = exp(i * interval / -tau);
        double vy = (*y)[i];

        sum_x += vx;
        sum_y += vy;
        sum_xx += vx * vx;
        sum_xy += vx * vy;
    }

    double mean_x = sum_x / m;
    double mean_y = sum_y / m;

    w = (sum_xy / m - mean_x * mean_y) / (sum_xx / m - mean_x * mean_x);
    b = mean_y - w * mean_x;
}

void EstimatedResult::calculate_loss() {
    int m = y->size();

    double loss_sum = 0;
    for (int i = 0; i < m; i++) {
        loss_sum += pow(exp(i * interval / -tau) * w + b - (*y)[i], 2);
    }

    loss = loss_sum / m;
}

double EstimatedResult::margin() {
    int m = y->size();
    double minimum = b + w;
    double maximum = b + w * exp(m * interval / -tau);
    return maximum - minimum;
}

EstimatedResult one_third_search(const Waveform& wave) {
    EstimatedResult result = one_third_search_inner(wave);
    double v0 = result.w + result.b;
    double v_inf = result.b;
    if (v0 >= v_inf || v_inf < 0 || result.loss > 1) {
        if (wave.rapid_decline_point_idx != -1 && wave.rapid_decline_point_idx < wave.values->size()) {
            wave.values->resize(wave.rapid_decline_point_idx);
            result = one_third_search_inner(wave);
        }
    }
    return result;
}

EstimatedResult one_third_search_inner(const Waveform& wave) {
    double l = Constant::MinTauValue / 10, r = Constant::MaxTauValue * 2; // range of tau

    while (l + Constant::SearchEpsilon < r) {
        double tau_l = (l + l + r) / 3;
        double tau_r = (l + r + r) / 3;

        EstimatedResult estimate_l(wave, tau_l);
        EstimatedResult estimate_r(wave, tau_r);

        if (estimate_l.loss < estimate_r.loss) {
            r = tau_r;
        } else {
            l = tau_l;
        }
    }

    return {wave, (l + r) / 2};
}

// y = w * exp(α * x) + b
EstimatedResult eigen_fit_exponential(const Waveform& wave) {
    // 使用三分法确定一个较好的初始tau值
    double l = Constant::MinTauValue / 10, r = Constant::MaxTauValue * 2;

    // 减少三分法的迭代次数，仅用于获取较好的初始值
    for (int i = 0; i < 20; ++i) { // 限制迭代次数
        double tau_l = (l + l + r) / 3;
        double tau_r = (l + r + r) / 3;

        EstimatedResult estimate_l(wave, tau_l);
        EstimatedResult estimate_r(wave, tau_r);

        if (estimate_l.loss < estimate_r.loss) {
            r = tau_r;
        } else {
            l = tau_l;
        }
    }

    // 使用三分法得到的较好初始值作为起点
    double initial_tau = (l + r) / 2;

    // 使用Eigen进行非线性最小二乘拟合
    double tau = initial_tau;
    double w;
    double b;

    const int maxIterations = 1000;
    const double tolerance = Constant::SearchEpsilon;

    // 首先计算初始参数下的loss作为参考
    {
        EstimatedResult initial_result(wave, initial_tau);
        w = initial_result.w;
        b = initial_result.b;
    }

    double current_loss = 0.0;
    for (int iter = 0; iter < maxIterations; ++iter) {
        Eigen::MatrixXd J(wave.values->size(), 3);
        Eigen::VectorXd r_vec(wave.values->size());

        // 计算每个数据点的残差和雅可比矩阵
        for (size_t i = 0; i < wave.values->size(); ++i) {
            double x = i * wave.interval; // 使用实际的时间间隔作为x值
            double y_measured = wave.values->operator[](i);
            double y_predicted = w * std::exp(-x / tau) + b; // 注意这里是-x/tau

            // 残差: r = y_measured - y_predicted
            double residual = y_measured - y_predicted;
            r_vec(i) = residual;
            current_loss += residual * residual;

            // 计算偏导数（雅可比矩阵的行）
            // 注意：模型是 y = w * exp(-x/tau) + b
            // dy/dtau = w * exp(-x/tau) * x / (tau*tau)
            J(i, 0) = w * std::exp(-x / tau) * x / (tau * tau);
            // dy/dw = exp(-x/tau)
            J(i, 1) = std::exp(-x / tau);
            // dy/db = 1
            J(i, 2) = 1.0;
        }

        current_loss = current_loss / wave.values->size();

        // 使用QR分解求解: J * Δp = r
        Eigen::VectorXd delta = J.colPivHouseholderQr().solve(r_vec);

        // 更新参数
        double new_tau = tau + delta(0);
        double new_w = w + delta(1);
        double new_b = b + delta(2);

        // 参数边界检查
        if (new_tau > Constant::MinTauValue && new_tau < Constant::MaxTauValue) {
            tau = new_tau;
        }
        w = new_w;
        b = new_b;

        // 检查收敛性
        if (delta.norm() < tolerance) {
            break;
        }
    }

    // 创建结果对象并确保loss字段正确设置
    EstimatedResult result(wave, tau);
    // 重新计算最终的w和b参数以确保一致性
    result.w = w;
    result.b = b;
    result.y = wave.values;
    result.interval = wave.interval;

    // 重新计算loss以确保它被正确设置
    double final_loss = 0.0;
    for (size_t i = 0; i < wave.values->size(); ++i) {
        double x = i * wave.interval;
        double y_measured = wave.values->operator[](i);
        double y_predicted = w * std::exp(-x / tau) + b;
        double residual = y_measured - y_predicted;
        final_loss += residual * residual;
    }
    result.loss = final_loss / wave.values->size();
    return result;
}

bool is_wave_going_down(const Waveform& wave) {
    const auto& y = *wave.values;
    int m = y.size();
    int n = m / 3;

    double sum_x = 0, sum_y = 0;
    double sum_xx = 0, sum_xy = 0;

    for (int i = m - n; i < m; i++) {
        double vx = i;
        double vy = y[i];

        sum_x += vx;
        sum_y += vy;
        sum_xx += vx * vx;
        sum_xy += vx * vy;
    }

    double mean_x = sum_x / n;
    double mean_y = sum_y / n;

    double w = (sum_xy / n - mean_x * mean_y) / (sum_xx / n - mean_x * mean_x);
    return w * n <= Constant::WaveGoingDownThreshold;
}

} // namespace Estimate
