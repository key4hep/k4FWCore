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

#include "IOSvc.h"

#include <Gaudi/PluginService.h>
#include <GaudiKernel/AnyDataWrapper.h>
#include <GaudiKernel/DataObject.h>
#include <GaudiKernel/GaudiException.h>
#include <GaudiKernel/IEventProcessor.h>
#include <GaudiKernel/IIncidentSvc.h>
#include <GaudiKernel/Incident.h>
#include <GaudiKernel/MsgStream.h>
#include <GaudiKernel/Service.h>
#include <GaudiKernel/StatusCode.h>

#include <podio/CollectionBase.h>
#include <podio/Frame.h>
#include <podio/FrameCategories.h>
#include <podio/Reader.h>
#include <podio/podioVersion.h>

#include "k4FWCore/FunctionalUtils.h"
#include "k4FWCore/GaudiChecks.h"
#include "k4FWCore/KeepDropSwitch.h"

#include <TROOT.h>
#include <TString.h>
#include <TSystem.h>
#include <TUrl.h>

#include <algorithm>
#include <array>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

StatusCode IOSvc::initialize() {
  StatusCode sc = Service::initialize();
  if (sc.isFailure()) {
    error() << "Unable to initialize base class Service." << endmsg;
    return sc;
  }

  if (!m_importedFromk4FWCore) {
    error() << "Use 'from k4FWCore import IOSvc' instead of 'from Configurables import IOSvc' to access the service"
            << endmsg;
  }
  if (m_outputType == "RNTuple") {
    m_outputType = "rntuple";
  }
  if (m_outputType != "default" && m_outputType != "ROOT" && m_outputType != "rntuple") {
    error() << "Unknown input type: " << m_outputType << ", expected ROOT, rntuple or default" << endmsg;
    return StatusCode::FAILURE;
  }

  if (!m_readingFileNames.empty()) {
    try {
      m_reader = podio::makeReader(m_readingFileNames.value());
    } catch (std::runtime_error& e) {
      error() << "Error when opening files: " << e.what() << endmsg;
      return StatusCode::FAILURE;
    }
    m_entries = m_reader->getEvents();
    debug() << "The input files have " << m_entries << " event entries available" << endmsg;
  }

  if ((m_entries && m_firstEventEntry >= m_entries) || m_firstEventEntry < 0) {
    error() << "First event entry is larger than the number of entries in the file or negative" << endmsg;
    return StatusCode::FAILURE;
  }

  m_nextEntry = m_firstEventEntry;

  m_switch = k4FWCore::KeepDropSwitch(m_outputCommands);

  m_incidentSvc = service("IncidentSvc");
  if (!m_incidentSvc) {
    error() << "Unable to locate IIncidentSvc interface" << endmsg;
    return StatusCode::FAILURE;
  }
  m_incidentSvc->addListener(this, IncidentType::EndEvent);

  m_dataSvc = service("EventDataSvc");
  if (!m_dataSvc) {
    error() << "Unable to locate the EventDataSvc" << endmsg;
    return StatusCode::FAILURE;
  }

  m_metadataSvc = service("MetadataSvc");
  if (!m_metadataSvc) {
    error() << "Unable to locate the MetadataSvc" << endmsg;
    return StatusCode::FAILURE;
  }
  if (m_reader) {
    if (std::ranges::contains(m_reader->getAvailableCategories(), podio::Category::Metadata) &&
        m_reader->getEntries(podio::Category::Metadata) > 0) {
      info() << "Setting metadata frame" << endmsg;
      m_metadataSvc->setFrame(m_reader->readFrame(podio::Category::Metadata, 0));
    }
  }

  K4_GAUDI_CHECK(selectCategoriesToCopy());

  m_hiveWhiteBoard = service("EventDataSvc");
  if (m_hiveWhiteBoard) {
    // Needs to enabled following the recommendation in
    // https://root.cern/manual/multi_threading/#explicit-multi-threading
    ROOT::EnableThreadSafety();
  }

  return StatusCode::SUCCESS;
}

StatusCode IOSvc::finalize() { return Service::finalize(); }

podio::Writer& IOSvc::getWriter() {
  if (!m_writer) {
    const auto& filename = m_writingFileName.value();
    // Interpret URLs as ROOT does, and only create directories for local files.
    const TUrl url(filename.c_str(), true);
    if (url.IsValid() && std::string_view(url.GetProtocol()) == "file") {
      // Expand ~ and environment variables like TFile does
      TString localPath = url.GetFile();
      gSystem->ExpandPathName(localPath);
      const auto parent = std::filesystem::path(localPath.Data()).parent_path();
      if (!parent.empty()) {
        std::error_code error;
        std::filesystem::create_directories(parent, error);
        if (error) {
          throw GaudiException("Cannot create output directory '" + parent.string() + "' for '" + filename +
                                   "': " + error.message(),
                               name(), StatusCode::FAILURE);
        }
      }
    }
    m_writer = podio::makeWriter(filename, m_outputType);
  }
  return *m_writer;
}

std::tuple<std::vector<podio::CollectionBase*>, std::vector<std::string>, podio::Frame> IOSvc::next() {
  podio::Frame frame;
  {
    std::lock_guard<std::mutex> lock(m_changeBufferLock);
    if (m_nextEntry < m_entries) {
      debug() << "Reading event " << m_nextEntry << endmsg;
#if PODIO_BUILD_VERSION <= PODIO_VERSION(1, 2, 0)
      frame = m_reader->readEvent(m_nextEntry);
#else
      debug() << "Reading collections " << m_collectionNames.value() << endmsg;
      frame = m_reader->readEvent(m_nextEntry, m_collectionNames);
#endif
    } else {
      return std::make_tuple(std::vector<podio::CollectionBase*>(), std::vector<std::string>(), std::move(frame));
    }
    m_nextEntry++;
    if (m_collectionNames.empty()) {
      m_collectionNames = frame.getAvailableCollections();
    }
  }

  auto collections = m_collectionNames.value() | std::views::transform([&frame](const auto& name) {
                       return const_cast<podio::CollectionBase*>(frame.get(name));
                     }) |
                     std::ranges::to<std::vector>();
  return {std::move(collections), m_collectionNames.value(), std::move(frame)};
}

StatusCode IOSvc::selectCategoriesToCopy() {
  if (m_copyInputCategories.empty()) {
    return StatusCode::SUCCESS;
  }
  const bool copyAll = std::ranges::find(m_copyInputCategories, "*") != m_copyInputCategories.end();
  if (copyAll && m_copyInputCategories.size() > 1) {
    error() << "CopyInputCategories: '*' selects all categories and cannot be combined with explicit category names"
            << endmsg;
    return StatusCode::FAILURE;
  }
  if (!m_reader) {
    // Nothing to copy without input files (the default is to copy all categories)
    debug() << "No input files, no frame categories will be copied" << endmsg;
    return StatusCode::SUCCESS;
  }

  // Categories handled by the framework itself, which are never copied
  static constexpr std::array<std::string_view, 3> reserved{podio::Category::Event, podio::Category::Metadata,
                                                            "configuration_metadata"};
  const auto isReserved = [](std::string_view cat) { return std::ranges::find(reserved, cat) != reserved.end(); };

  const auto available = m_reader->getAvailableCategories();
  if (copyAll) {
    for (const auto cat : available) {
      if (!isReserved(cat)) {
        m_categoriesToCopy.emplace(cat);
      }
    }
    return StatusCode::SUCCESS;
  }

  for (const auto& cat : m_copyInputCategories) {
    if (isReserved(cat)) {
      warning() << "Frame category '" << cat << "' is handled by the framework and cannot be copied, ignoring it"
                << endmsg;
    } else if (std::ranges::find(available, cat) == available.end()) {
      warning() << "Frame category '" << cat << "' requested in CopyInputCategories is not present in the input files"
                << endmsg;
    } else {
      m_categoriesToCopy.insert(cat);
    }
  }
  return StatusCode::SUCCESS;
}

StatusCode IOSvc::copyInputFrames() {
  for (const auto& cat : m_categoriesToCopy) {
    const auto nEntries = m_reader->getEntries(cat);
    try {
      for (size_t i = 0; i < nEntries; ++i) {
        getWriter().writeFrame(m_reader->readFrame(cat, i), cat);
      }
    } catch (const std::exception& e) {
      // e.g. the frames of a category in different input files have different collections
      error() << "Error when copying frame category '" << cat << "' from the input files: " << e.what() << endmsg;
      return StatusCode::FAILURE;
    }
    info() << "Copied " << nEntries << " frame(s) of category '" << cat << "' from the input to the output" << endmsg;
  }
  return StatusCode::SUCCESS;
}

// After every event if there is still a frame in the TES
// that means it hasn't been written so the collections inside the Frame
// should be removed so that they are deleted when the Frame is deleted
// and not deleted when clearing the store
void IOSvc::handle(const Incident& incident) {
  if (m_reader.has_value() && incident.type() == "EndEvent" && m_nextEntry >= m_entries) {
    debug() << "Reached the end of the input file. Scheduling a stop of the event loop" << endmsg;
    auto ep = serviceLocator()->as<IEventProcessor>();
    StatusCode sc = ep->stopRun();
    if (sc.isFailure()) {
      error() << "Error when stopping run" << endmsg;
      throw GaudiException("Error when stopping run", name(), StatusCode::FAILURE);
    }
  }

  StatusCode code;
  if (m_hiveWhiteBoard) {
    if (!incident.context().valid()) {
      info() << "No context found in IOSvc" << endmsg;
      return;
    }
    debug() << "Setting store to " << incident.context().slot() << endmsg;
    code = m_hiveWhiteBoard->selectStore(incident.context().slot());
    if (code.isFailure()) {
      error() << "Error when setting store" << endmsg;
      throw GaudiException("Error when setting store", name(), StatusCode::FAILURE);
    }
  }
  DataObject* p;
  code = m_dataSvc->retrieveObject("/Event" + k4FWCore::frameLocation, p);
  if (code.isFailure()) {
    return;
  }

  auto frame = dynamic_cast<AnyDataWrapper<podio::Frame>*>(p);
  if (!frame) {
    error() << "Expected Frame in " << k4FWCore::frameLocation << " but there was something else" << endmsg;
    return;
  }
  for (const auto& coll : frame->getData().getAvailableCollections()) {
    DataObject* collPtr;
    code = m_dataSvc->retrieveObject("/Event/" + coll, collPtr);
    if (code.isSuccess()) {
      debug() << "Removing the collection: " << coll << " from the store" << endmsg;
      code = m_dataSvc->unregisterObject(collPtr);
      auto storePtr = dynamic_cast<AnyDataWrapper<std::unique_ptr<podio::CollectionBase>>*>(collPtr);
      storePtr->getData().release();
      delete storePtr;
    } else {
      error() << "Expected collection " << coll << " in the store but it was not found" << endmsg;
    }
  }
}

std::vector<std::string> IOSvc::getAvailableCollections() {
  if (m_reader) {
    return m_reader->readFrame(podio::Category::Event, m_nextEntry).getAvailableCollections();
  }
  throw GaudiException("Reader is not initialized", name(), StatusCode::FAILURE);
  return {};
}

bool IOSvc::checkIfWriteCollection(const std::string& collName, const std::string_view collType) const {
  return m_switch.isOn(collName, collType);
}

DECLARE_COMPONENT(IOSvc)
