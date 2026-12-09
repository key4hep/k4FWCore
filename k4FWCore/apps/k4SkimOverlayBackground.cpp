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

// k4-skim-overlay-background: shrinks background files for OverlayTiming by
// keeping only what it would overlay. For every event it keeps
//
//   * the hit collections given a time window, with only the hits OverlayTiming
//     would select with that window, using the same selection (see
//     k4FWCore/OverlayTimeSelection.h); calorimeter hits keep the contributions
//     it would overlay, all of them with --keep-all-contributions;
//   * the MCParticles referenced by the hits and contributions kept, without
//     their parent and daughter relations;
//   * the EventHeader and the event parameters.
//
// Every other collection is dropped. The other categories (e.g. metadata) are
// copied from the input, and the skim settings are added to the metadata.
//
// The skimmed files can be overlaid with the same TimeWindows, ApplyTimeOfFlight
// and KeepAllHitContributions (or with a narrower window, no time of flight
// change, and KeepAllHitContributions=False when skimmed with it), and only with
// bunch crossings whose time offsets were given with --bx-offset. OverlayTiming
// shifts a background event overlaid in bunch crossing i of the train by
// i * Delta_t, with i from -(PhysicsBX - 1) to NBunchtrain - PhysicsBX; the
// default, a single bunch crossing, is offset 0.

#include "k4FWCore/OverlayTimeSelection.h"

#include <edm4hep/CaloHitContributionCollection.h>
#include <edm4hep/EventHeaderCollection.h>
#include <edm4hep/MCParticleCollection.h>
#include <edm4hep/MutableSimCalorimeterHit.h>
#include <edm4hep/SimCalorimeterHitCollection.h>
#include <edm4hep/SimTrackerHitCollection.h>

#include <podio/Frame.h>
#include <podio/FrameCategories.h>
#include <podio/Reader.h>
#include <podio/Writer.h>

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using k4FWCore::overlay::contributions_to_overlay;
using k4FWCore::overlay::has_contribution_in_window;
using k4FWCore::overlay::hit_time_window;
using k4FWCore::overlay::is_in_window;

constexpr auto kProgram = "k4-skim-overlay-background";
// Prefix of the metadata parameters recording the skim settings
constexpr auto kMetaPrefix = "k4SkimOverlayBackground.";

struct Options {
  std::vector<std::string> inputs;
  std::string output;
  // Collection name -> (start, stop), as in OverlayTiming.TimeWindows
  std::map<std::string, std::pair<float, float>> windows;
  bool applyTimeOfFlight{true};
  std::vector<float> bxOffsets;
  bool keepAllContributions{false};
  std::string mcParticles{"MCParticles"};
  std::string eventHeader{"EventHeader"};
};

void printUsage(std::ostream& os) {
  os << "Usage: " << kProgram << " -o OUTPUT [options] INPUT [INPUT ...]\n"
     << "\n"
     << "Keeps only the background hits OverlayTiming would overlay, the MCParticles they point at\n"
     << "and the EventHeader. Every collection without a time window is dropped.\n"
     << "\n"
     << "Options:\n"
     << "  -o, --output FILE           output file (required)\n"
     << "  -w, --window NAME START STOP\n"
     << "                              time window [ns] of the SimTrackerHit or SimCalorimeterHit\n"
     << "                              collection NAME, as in OverlayTiming.TimeWindows (repeatable)\n"
     << "  --no-time-of-flight         windows apply to the absolute hit time, as with\n"
     << "                              OverlayTiming.ApplyTimeOfFlight=False\n"
     << "  --bx-offset T               time offset [ns] of a bunch crossing the files will be\n"
     << "                              overlaid in, i * Delta_t (repeatable, default 0 only)\n"
     << "  --keep-all-contributions    keep all the contributions of a selected calorimeter hit, as\n"
     << "                              with OverlayTiming.KeepAllHitContributions=True\n"
     << "  --mcparticles NAME          MCParticle collection (default MCParticles)\n"
     << "  --event-header NAME         EventHeader collection (default EventHeader)\n"
     << "  -h, --help                  show this help\n";
}

float parseFloat(const std::string& value, const std::string& what) {
  try {
    std::size_t pos = 0;
    const float result = std::stof(value, &pos);
    if (pos != value.size()) {
      throw std::invalid_argument(value);
    }
    return result;
  } catch (const std::exception&) {
    throw std::invalid_argument("Invalid " + what + ": '" + value + "'");
  }
}

Options parseArguments(int argc, char** argv) {
  Options opts;
  const auto next = [&](int& i, const std::string& flag) -> std::string {
    if (i + 1 >= argc) {
      throw std::invalid_argument("Missing value for " + flag);
    }
    return argv[++i];
  };
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "-h" || arg == "--help") {
      printUsage(std::cout);
      std::exit(EXIT_SUCCESS);
    } else if (arg == "-o" || arg == "--output") {
      opts.output = next(i, arg);
    } else if (arg == "-w" || arg == "--window") {
      const auto name = next(i, arg);
      const auto start = parseFloat(next(i, arg), "window start for " + name);
      const auto stop = parseFloat(next(i, arg), "window stop for " + name);
      if (!opts.windows.emplace(name, std::make_pair(start, stop)).second) {
        throw std::invalid_argument("Time window given twice for " + name);
      }
    } else if (arg == "--no-time-of-flight") {
      opts.applyTimeOfFlight = false;
    } else if (arg == "--bx-offset") {
      opts.bxOffsets.push_back(parseFloat(next(i, arg), "bunch crossing offset"));
    } else if (arg == "--keep-all-contributions") {
      opts.keepAllContributions = true;
    } else if (arg == "--mcparticles") {
      opts.mcParticles = next(i, arg);
    } else if (arg == "--event-header") {
      opts.eventHeader = next(i, arg);
    } else if (arg.starts_with("-")) {
      throw std::invalid_argument("Unknown option " + arg);
    } else {
      opts.inputs.push_back(arg);
    }
  }
  if (opts.output.empty()) {
    throw std::invalid_argument("No output file given");
  }
  if (opts.inputs.empty()) {
    throw std::invalid_argument("No input file given");
  }
  if (opts.windows.empty()) {
    throw std::invalid_argument("No time window given, nothing would be kept");
  }
  if (std::ranges::find(opts.inputs, opts.output) != opts.inputs.end()) {
    throw std::invalid_argument("The output file is also an input file");
  }
  if (opts.bxOffsets.empty()) {
    opts.bxOffsets.push_back(0.f);
  }
  return opts;
}

template <typename T>
void copyParameters(const podio::Frame& from, podio::Frame& to) {
  for (const auto& key : from.getParameterKeys<T>()) {
    if (auto value = from.getParameter<std::vector<T>>(key); value.has_value()) {
      to.putParameter(key, std::move(value.value()));
    }
  }
}

void copyAllParameters(const podio::Frame& from, podio::Frame& to) {
  copyParameters<int>(from, to);
  copyParameters<float>(from, to);
  copyParameters<double>(from, to);
  copyParameters<std::string>(from, to);
}

// Name of the collection holding the object with collection ID collID, if the frame has one
std::optional<std::string> collectionName(const podio::Frame& frame, uint32_t collID) {
  for (const auto& name : frame.getAvailableCollections()) {
    if (const auto* coll = frame.get(name); coll != nullptr && coll->getID() == collID) {
      return name;
    }
  }
  return std::nullopt;
}

// What is known about the layout of the input events: which windowed collections hold tracker or
// calorimeter hits, where the contributions of the calorimeter hits are stored, and with that the
// collections that have to be read
struct Layout {
  std::vector<std::string> trackerColls;
  std::vector<std::string> caloColls;
  std::map<std::string, std::string> contributionColls; // calorimeter hits -> contributions
  bool hasMCParticles{false};
  bool hasEventHeader{false};
  std::vector<std::string> collsToRead;
};

Layout discoverLayout(const podio::Frame& frame, const Options& opts) {
  Layout layout;
  const auto available = frame.getAvailableCollections();
  const auto isAvailable = [&](const std::string& name) { return std::ranges::find(available, name) != available.end(); };
  for (const auto& [name, window] : opts.windows) {
    const auto* coll = frame.get(name);
    if (coll == nullptr) {
      // OverlayTiming skips a collection missing in a background event as well
      std::cerr << kProgram << ": WARNING collection " << name << " not found in the input, skipped\n";
      continue;
    }
    if (dynamic_cast<const edm4hep::SimTrackerHitCollection*>(coll) != nullptr) {
      layout.trackerColls.push_back(name);
    } else if (const auto* caloColl = dynamic_cast<const edm4hep::SimCalorimeterHitCollection*>(coll)) {
      layout.caloColls.push_back(name);
      // The contributions are kept in the collection they were read from, found through the first
      // hit with any. Otherwise the ddsim convention is assumed, if there is such a collection
      std::optional<std::string> contribName;
      for (const auto& hit : *caloColl) {
        if (!hit.getContributions().empty()) {
          contribName = collectionName(frame, hit.getContributions()[0].getObjectID().collectionID);
          break;
        }
      }
      if (!contribName.has_value() && isAvailable(name + "Contributions")) {
        contribName = name + "Contributions";
      }
      layout.contributionColls[name] = contribName.value_or(name + "Contributions");
      if (contribName.has_value()) {
        layout.collsToRead.push_back(contribName.value());
      }
    } else {
      throw std::runtime_error("Collection " + name + " is a " + std::string(coll->getTypeName()) +
                               ", only SimTrackerHit and SimCalorimeterHit collections can be skimmed");
    }
    layout.collsToRead.push_back(name);
  }
  layout.hasMCParticles = isAvailable(opts.mcParticles);
  if (layout.hasMCParticles) {
    if (dynamic_cast<const edm4hep::MCParticleCollection*>(frame.get(opts.mcParticles)) == nullptr) {
      throw std::runtime_error("Collection " + opts.mcParticles + " is not an MCParticle collection");
    }
    layout.collsToRead.push_back(opts.mcParticles);
  }
  layout.hasEventHeader = isAvailable(opts.eventHeader);
  if (layout.hasEventHeader) {
    layout.collsToRead.push_back(opts.eventHeader);
  }
  std::ranges::sort(layout.collsToRead);
  const auto [first, last] = std::ranges::unique(layout.collsToRead);
  layout.collsToRead.erase(first, last);
  return layout;
}

struct Counts {
  std::size_t in{0};
  std::size_t out{0};
};

struct Stats {
  std::map<std::string, Counts> hits;
  std::map<std::string, Counts> contributions;
  Counts particles;
  std::size_t events{0};
};

// Copies the MCParticles referenced by the hits kept, in their original order and without their
// parent and daughter relations, and maps the input particles to their copies
class ParticleSubset {
public:
  explicit ParticleSubset(const edm4hep::MCParticleCollection* particles)
      : m_particles(particles), m_newIndex(particles ? particles->size() : 0, -1) {}

  // Marks the particle of a kept hit or contribution as needed
  void use(const edm4hep::MCParticle& particle) {
    if (const auto index = indexOf(particle); index.has_value()) {
      m_newIndex[index.value()] = 0;
    }
  }

  // Copies the marked particles, once every hit has been looked at
  edm4hep::MCParticleCollection copy() {
    edm4hep::MCParticleCollection out;
    for (std::size_t i = 0; i < m_newIndex.size(); ++i) {
      if (m_newIndex[i] == 0) {
        m_newIndex[i] = static_cast<int>(out.size());
        out.push_back((*m_particles)[i].clone(false));
      }
    }
    return out;
  }

  // The copy of the particle in out, if it was copied
  std::optional<edm4hep::MCParticle> copyOf(const edm4hep::MCParticle& particle,
                                            const edm4hep::MCParticleCollection& out) const {
    if (const auto index = indexOf(particle); index.has_value() && m_newIndex[index.value()] >= 0) {
      return out[m_newIndex[index.value()]];
    }
    return std::nullopt;
  }

private:
  // Index of the particle in the input collection, if it is one of its particles
  std::optional<std::size_t> indexOf(const edm4hep::MCParticle& particle) const {
    if (m_particles == nullptr || !particle.isAvailable()) {
      return std::nullopt;
    }
    const auto id = particle.getObjectID();
    if (id.collectionID != m_particles->getID() || id.index < 0 ||
        static_cast<std::size_t>(id.index) >= m_particles->size()) {
      return std::nullopt;
    }
    return static_cast<std::size_t>(id.index);
  }

  const edm4hep::MCParticleCollection* m_particles;
  std::vector<int> m_newIndex; // -1 not needed, 0 needed (before copy()), index of the copy after
};

// Whether OverlayTiming would overlay the tracker hit in any of the bunch crossings
bool keepTrackerHit(const edm4hep::SimTrackerHit& hit, const std::pair<float, float>& window, const Options& opts) {
  const auto hitWindow = hit_time_window(hit.getPosition(), window.first, window.second, opts.applyTimeOfFlight);
  return std::ranges::any_of(opts.bxOffsets,
                             [&](float offset) { return is_in_window(hit.getTime() + offset, hitWindow); });
}

// Indices (in the hit) of the contributions OverlayTiming would overlay in any of the bunch
// crossings, empty if the hit would not be overlaid in any of them
std::vector<std::size_t> contributionsToKeep(const edm4hep::SimCalorimeterHit& hit,
                                             const std::pair<float, float>& window, const Options& opts) {
  const auto contribs = hit.getContributions();
  std::vector<bool> keep(contribs.size(), false);
  const auto hitWindow = hit_time_window(hit.getPosition(), window.first, window.second, opts.applyTimeOfFlight);
  for (const auto offset : opts.bxOffsets) {
    auto selected = contributions_to_overlay(hit, offset, hitWindow, opts.keepAllContributions);
    if (!has_contribution_in_window(selected, offset, hitWindow)) {
      continue;
    }
    for (const auto& contrib : selected) {
      for (std::size_t i = 0; i < contribs.size(); ++i) {
        if (contribs[i] == contrib) {
          keep[i] = true;
        }
      }
    }
  }
  std::vector<std::size_t> indices;
  for (std::size_t i = 0; i < keep.size(); ++i) {
    if (keep[i]) {
      indices.push_back(i);
    }
  }
  return indices;
}

podio::Frame skimEvent(const podio::Frame& in, const Layout& layout, const Options& opts, Stats& stats) {
  podio::Frame out;
  copyAllParameters(in, out);

  const auto* particles =
      layout.hasMCParticles ? &in.get<edm4hep::MCParticleCollection>(opts.mcParticles) : nullptr;
  ParticleSubset subset(particles);

  // Select the hits first, to know which particles are needed
  std::map<std::string, std::vector<edm4hep::SimTrackerHit>> keptTracker;
  for (const auto& name : layout.trackerColls) {
    const auto& coll = in.get<edm4hep::SimTrackerHitCollection>(name);
    const auto& window = opts.windows.at(name);
    auto& kept = keptTracker[name];
    for (const auto& hit : coll) {
      if (keepTrackerHit(hit, window, opts)) {
        kept.push_back(hit);
        subset.use(hit.getParticle());
      }
    }
    stats.hits[name].in += coll.size();
    stats.hits[name].out += kept.size();
  }
  std::map<std::string, std::vector<std::pair<edm4hep::SimCalorimeterHit, std::vector<std::size_t>>>> keptCalo;
  for (const auto& name : layout.caloColls) {
    const auto& coll = in.get<edm4hep::SimCalorimeterHitCollection>(name);
    const auto& window = opts.windows.at(name);
    auto& kept = keptCalo[name];
    for (const auto& hit : coll) {
      stats.contributions[name].in += hit.getContributions().size();
      auto indices = contributionsToKeep(hit, window, opts);
      if (indices.empty()) {
        continue;
      }
      for (const auto i : indices) {
        subset.use(hit.getContributions()[i].getParticle());
      }
      stats.contributions[name].out += indices.size();
      kept.emplace_back(hit, std::move(indices));
    }
    stats.hits[name].in += coll.size();
    stats.hits[name].out += kept.size();
  }

  auto outParticles = subset.copy();
  stats.particles.in += particles ? particles->size() : 0;
  stats.particles.out += outParticles.size();

  for (const auto& [name, hits] : keptTracker) {
    edm4hep::SimTrackerHitCollection ocoll;
    for (const auto& hit : hits) {
      auto nhit = hit.clone(false);
      if (const auto particle = subset.copyOf(hit.getParticle(), outParticles); particle.has_value()) {
        nhit.setParticle(particle.value());
      }
      ocoll.push_back(nhit);
    }
    out.put(std::move(ocoll), name);
  }
  for (const auto& [name, hits] : keptCalo) {
    edm4hep::SimCalorimeterHitCollection ocoll;
    edm4hep::CaloHitContributionCollection ocontribs;
    for (const auto& [hit, indices] : hits) {
      // As in OverlayTiming, the energy of a hit is the sum of the energies of the contributions it keeps
      auto nhit = hit.clone(false);
      nhit.setEnergy(0);
      const auto contribs = hit.getContributions();
      for (const auto i : indices) {
        auto ncontrib = contribs[i].clone(false);
        if (const auto particle = subset.copyOf(contribs[i].getParticle(), outParticles); particle.has_value()) {
          ncontrib.setParticle(particle.value());
        }
        nhit.addMCParticleContribution(ncontrib);
        ocontribs.push_back(ncontrib);
      }
      ocoll.push_back(nhit);
    }
    out.put(std::move(ocoll), name);
    out.put(std::move(ocontribs), layout.contributionColls.at(name));
  }

  if (layout.hasMCParticles) {
    out.put(std::move(outParticles), opts.mcParticles);
  }
  if (layout.hasEventHeader) {
    edm4hep::EventHeaderCollection headers;
    for (const auto& header : in.get<edm4hep::EventHeaderCollection>(opts.eventHeader)) {
      headers.push_back(header.clone());
    }
    out.put(std::move(headers), opts.eventHeader);
  }
  ++stats.events;
  return out;
}

// Records the skim settings, so that the files can be checked against the overlay configuration
void addSkimParameters(podio::Frame& frame, const Options& opts) {
  std::vector<std::string> names;
  std::vector<double> starts, stops;
  for (const auto& [name, window] : opts.windows) {
    names.push_back(name);
    starts.push_back(window.first);
    stops.push_back(window.second);
  }
  const std::string prefix = kMetaPrefix;
  frame.putParameter(prefix + "TimeWindowCollections", std::move(names));
  frame.putParameter(prefix + "TimeWindowStart", std::move(starts));
  frame.putParameter(prefix + "TimeWindowStop", std::move(stops));
  frame.putParameter(prefix + "ApplyTimeOfFlight", static_cast<int>(opts.applyTimeOfFlight));
  frame.putParameter(prefix + "KeepAllHitContributions", static_cast<int>(opts.keepAllContributions));
  frame.putParameter(prefix + "BunchCrossingOffsets",
                     std::vector<double>(opts.bxOffsets.begin(), opts.bxOffsets.end()));
}

void printStats(const Stats& stats) {
  const auto line = [](const std::string& what, const Counts& c) {
    const double frac = c.in > 0 ? 100. * static_cast<double>(c.out) / static_cast<double>(c.in) : 0.;
    std::cout << "  " << what << ": " << c.out << " / " << c.in << " kept (" << frac << "%)\n";
  };
  std::cout << kProgram << ": skimmed " << stats.events << " events\n";
  for (const auto& [name, counts] : stats.hits) {
    line(name, counts);
  }
  for (const auto& [name, counts] : stats.contributions) {
    line(name + " contributions", counts);
  }
  line("MCParticles", stats.particles);
}

int run(const Options& opts) {
  auto reader = podio::makeReader(opts.inputs);
  if (const auto dir = std::filesystem::path(opts.output).parent_path(); !dir.empty()) {
    std::filesystem::create_directories(dir);
  }
  auto writer = podio::makeWriter(opts.output);

  const auto nEvents = reader.getEntries(podio::Category::Event);
  Stats stats;
  std::optional<Layout> layout;
  for (std::size_t i = 0; i < nEvents; ++i) {
    std::optional<podio::Frame> frame;
    if (layout.has_value()) {
      try {
        frame.emplace(reader.readEvent(i, layout->collsToRead));
      } catch (const std::invalid_argument&) {
        // A collection read so far is missing in this event: work the layout out again
        layout.reset();
      }
    }
    if (!layout.has_value()) {
      frame.emplace(reader.readEvent(i));
      layout = discoverLayout(frame.value(), opts);
    }
    writer.writeFrame(skimEvent(frame.value(), layout.value(), opts, stats), podio::Category::Event);
  }

  // The other categories are copied as they are, with the skim settings added to the metadata
  bool hasMetadata = false;
  for (const auto category : reader.getAvailableCategories()) {
    if (category == podio::Category::Event) {
      continue;
    }
    const std::string name(category);
    const auto nEntries = reader.getEntries(name);
    // The metadata of the input files is expected to be the same, only the first entry is kept
    const auto nCopied = (name == podio::Category::Metadata && nEntries > 0) ? 1 : nEntries;
    for (std::size_t i = 0; i < nCopied; ++i) {
      auto frame = reader.readFrame(name, i);
      if (name == podio::Category::Metadata) {
        addSkimParameters(frame, opts);
        hasMetadata = true;
      }
      writer.writeFrame(frame, name);
    }
  }
  if (!hasMetadata) {
    podio::Frame metadata;
    addSkimParameters(metadata, opts);
    writer.writeFrame(metadata, podio::Category::Metadata);
  }
  writer.finish();

  printStats(stats);
  return EXIT_SUCCESS;
}

} // namespace

int main(int argc, char** argv) {
  Options opts;
  try {
    opts = parseArguments(argc, argv);
  } catch (const std::invalid_argument& e) {
    std::cerr << kProgram << ": " << e.what() << "\n\n";
    printUsage(std::cerr);
    return EXIT_FAILURE;
  }
  try {
    return run(opts);
  } catch (const std::exception& e) {
    std::cerr << kProgram << ": ERROR " << e.what() << '\n';
    return EXIT_FAILURE;
  }
}
