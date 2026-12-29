#pragma once
#include "sampler.hpp"

namespace Sampler {
class AdaptiveCapture {
  public:
    bool extend(const Config::SamplingConfig&, Result::SamplingResult&, InstantAi::ContinuousSchedule&);
    bool collect(Sampler&, Config::SamplingConfig&, Result::SamplingResult&);

  private:
    bool more(const Config::SamplingConfig&, Result::SamplingResult&, double cost);
    int stalled = 0, biased = 0;
    double previous = -1;
};
} // namespace Sampler
