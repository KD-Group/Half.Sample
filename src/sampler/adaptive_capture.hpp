#pragma once
#include "sampler.hpp"

namespace Sampler {
class AdaptiveCapture {
  public:
    bool extend(const Config::SamplingConfig&, Result::SamplingResult&, InstantAi::ContinuousSchedule&);
    static void select_prefix(Config::SamplingConfig&, Result::SamplingResult&);
    bool collect(Sampler&, Config::SamplingConfig&, Result::SamplingResult&);

  private:
    bool more(const Config::SamplingConfig&, Result::SamplingResult&, double cost);
    bool last_valid = false;
    int stalled = 0, biased = 0;
    double previous = -1;
};
} // namespace Sampler
