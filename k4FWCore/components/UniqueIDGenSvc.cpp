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
#include "UniqueIDGenSvc.h"

#include <Gaudi/PluginService.h>
#include <GaudiKernel/ISvcLocator.h>
#include <GaudiKernel/MsgStream.h>

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <limits>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

constexpr size_t event_num_digits = std::numeric_limits<UniqueIDGenSvc::event_num_t>::digits;
constexpr size_t run_num_digits = std::numeric_limits<UniqueIDGenSvc::run_num_t>::digits;
constexpr size_t seed_digits = std::numeric_limits<UniqueIDGenSvc::seed_t>::digits;
constexpr size_t name_digits = std::numeric_limits<size_t>::digits;

// std::hash is implementation-defined (libc++ hashes a std::bitset by XOR-ing its words, which leaves the
// event number out of the lower 32 bits), while std::seed_seq::generate is fully specified by the standard.
// This gives the same IDs with every standard library, with all the inputs mixed into all the bits.
size_t seedSeqID(UniqueIDGenSvc::seed_t seed, UniqueIDGenSvc::event_num_t evt_num, UniqueIDGenSvc::run_num_t run_num,
                 const std::string& name) {
  std::vector<std::uint32_t> words;
  words.reserve(8 + name.size());
  const auto add = [&words](std::uint64_t value) {
    words.push_back(static_cast<std::uint32_t>(value));
    words.push_back(static_cast<std::uint32_t>(value >> 32));
  };
  add(seed);
  add(static_cast<std::uint64_t>(evt_num));
  add(static_cast<std::uint64_t>(run_num));
  add(name.size());
  for (const unsigned char c : name) {
    words.push_back(c);
  }

  std::seed_seq seq(words.begin(), words.end());
  std::array<std::uint32_t, 2> out{};
  seq.generate(out.begin(), out.end());
  return static_cast<size_t>((static_cast<std::uint64_t>(out[1]) << 32) | out[0]);
}

// Previous implementation, kept to be able to reproduce older results
size_t legacyID(UniqueIDGenSvc::seed_t seed, UniqueIDGenSvc::event_num_t evt_num, UniqueIDGenSvc::run_num_t run_num,
                const std::string& name) {
  std::bitset<seed_digits> seed_bits = seed;
  std::bitset<event_num_digits> event_num_bits = evt_num;
  std::bitset<run_num_digits> run_num_bits = run_num;
  std::bitset<name_digits> name_bits = std::hash<std::string>{}(name);

  std::bitset<seed_digits + event_num_digits + run_num_digits + name_digits> combined_bits;

  for (size_t i = 0; i < name_digits; i++) {
    combined_bits[i] = name_bits[i];
  }
  for (size_t i = 0; i < run_num_digits; i++) {
    combined_bits[i + name_digits] = run_num_bits[i];
  }
  for (size_t i = 0; i < event_num_digits; i++) {
    combined_bits[i + run_num_digits + name_digits] = event_num_bits[i];
  }
  for (size_t i = 0; i < seed_digits; i++) {
    combined_bits[i + event_num_digits + run_num_digits + name_digits] = seed_bits[i];
  }

  return std::hash<std::bitset<seed_digits + event_num_digits + run_num_digits + name_digits>>{}(combined_bits);
}

} // namespace

UniqueIDGenSvc::UniqueIDGenSvc(const std::string& name, ISvcLocator* svcLoc) : base_class(name, svcLoc) {}

size_t UniqueIDGenSvc::getUniqueID(event_num_t evt_num, run_num_t run_num, const std::string& name) const {
  const auto hash = m_legacyHash ? legacyID(m_seed.value(), evt_num, run_num, name)
                                 : seedSeqID(m_seed.value(), evt_num, run_num, name);

  debug() << std::format("Generated ID {} for algorithm '{}' and evt_num={}, run_num={} (seed={})", hash, name, evt_num,
                         run_num, m_seed.value())
          << endmsg;

  if (m_checkDuplicates) {
    auto [it, inserted] = [=, this, &name]() {
      std::lock_guard<std::mutex> lock(m_mutex);
      return m_uniqueIDs.insert({hash, {evt_num, run_num, name}});
    }();
    if (!inserted) {
      const auto& [id_evt, id_run, id_name] = it->second;
      throw std::runtime_error(
          std::format("Duplicate ID for event number, run number and algorithm name: {}, {}, \"{}\". "
                      "ID already assigned to: {}, {}, \"{}\"",
                      evt_num, run_num, name, id_evt, id_run, id_name));
    }
  }

  return hash;
}

DECLARE_COMPONENT(UniqueIDGenSvc)
