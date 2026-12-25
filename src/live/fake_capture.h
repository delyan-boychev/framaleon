// SPDX-License-Identifier: GPL-3.0-or-later
// For tests: plays a file as if it came from a capture card, with faults given as "name=value,...":
//   ppm=P          the card's clock runs this much faster than the host's
//   transfer=MS    how long after its timestamp a frame arrives
//   jitter=MS      up to this much more, at random
//   drop=N         every Nth frame never arrives
//   repeat=N       every Nth frame shows the one before it again
//   unplug=S       the card is gone after S seconds
//   back=S         and returns after S more, with new frame numbers (default 1)
#pragma once

#include "live/capture.h"
#include "live/file_source.h"

#include <memory>
#include <string>

namespace framaleon::live {

std::unique_ptr<CaptureSource> openFakeCapture(const std::string& faults, const FileSourceOptions& file);

} // namespace framaleon::live
