/*
 * Copyright (c) 2014-2024 Key4hep-Project.
 *
 * This file is part of Key4hep.
 * See https://key4hep.github.io/key4hep-doc/ for further info.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#ifndef K4FWCORE_OVERLAYTIMESELECTION_H
#define K4FWCORE_OVERLAYTIMESELECTION_H

// The time selection of the hits overlaid by OverlayTiming. It is shared with
// k4-skim-overlay-background, which drops the background hits OverlayTiming
// would never overlay, so that both select the hits in exactly the same way.

#include <edm4hep/SimCalorimeterHit.h>

#include <TMath.h>

#include <algorithm>
#include <cmath>
#include <ranges>
#include <utility>

namespace k4FWCore::overlay {

// Returns the time of flight of light from the interaction point to pos, in ns.
// Assumming positions in mm, then mm/m/s = 10^-3 s = 10^6 ns
template <typename T>
float time_of_flight(const T& pos) {
  return std::sqrt((pos[0] * pos[0]) + (pos[1] * pos[1]) + (pos[2] * pos[2])) / TMath::C() * 1e6;
}

// The (start, stop) time window for a hit at pos. With applyTimeOfFlight the window is moved by
// the time of flight of light from the interaction point to pos, otherwise it is left as is.
// Used for every hit, signal and background, tracker and calorimeter, so that they are all
// selected in the same way
template <typename T>
std::pair<float, float> hit_time_window(const T& pos, float start, float stop, bool applyTimeOfFlight) {
  const float tof = applyTimeOfFlight ? time_of_flight(pos) : 0.f;
  return {start + tof, stop + tof};
}

// Whether time is inside the window (start, stop)
inline bool is_in_window(float time, const std::pair<float, float>& window) {
  return (time > window.first) && (time < window.second);
}

// The contributions of the hit to overlay: all of them if keepAll, otherwise only those inside
// the window once shifted by timeShift
inline auto contributions_to_overlay(const edm4hep::SimCalorimeterHit& hit, float timeShift,
                                     const std::pair<float, float>& window, bool keepAll) {
  return hit.getContributions() | std::views::filter([=](const auto& contrib) {
           return keepAll || is_in_window(contrib.getTime() + timeShift, window);
         });
}

// Whether at least one of the contributions, shifted by timeShift, is inside the window.
// Taken by reference, so that a filter view remembers the first contribution it has found
// and iterating over it afterwards does not search for it again
bool has_contribution_in_window(auto& contribs, float timeShift, const std::pair<float, float>& window) {
  return std::ranges::any_of(contribs,
                             [&](const auto& contrib) { return is_in_window(contrib.getTime() + timeShift, window); });
}

} // namespace k4FWCore::overlay

#endif // K4FWCORE_OVERLAYTIMESELECTION_H
