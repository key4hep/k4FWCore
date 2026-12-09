#
# Copyright (c) 2014-2024 Key4hep-Project.
#
# This file is part of Key4hep.
# See https://key4hep.github.io/key4hep-doc/ for further info.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#

# Loaded after one of the TestOverlayTiming*.py options files, it overlays the
# copies of its background files skimmed by k4-skim-overlay-background, written
# next to them in the directory given with --skimDir. The output has to be the
# same as with the original background files.

import os

from Configurables import OverlayTiming
from k4FWCore.parseArgs import parser

parser.add_argument(
    "--skimDir",
    required=True,
    help="Directory, next to each background file, holding its skimmed copy",
)
skim_dir = parser.parse_known_args()[0].skimDir

overlay = OverlayTiming("OverlayTiming")
overlay.BackgroundFileNames = [
    [os.path.join(os.path.dirname(f), skim_dir, os.path.basename(f)) for f in group]
    for group in overlay.BackgroundFileNames
]
