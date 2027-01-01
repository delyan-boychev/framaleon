// SPDX-License-Identifier: GPL-3.0-or-later
// Puts a new version in the place of this one: the installer does it on Windows, installer/update_macos.sh on macOS.
#pragma once

#include <string>

namespace framaleon::live {

// Whether this copy can be replaced. Not when it runs from a disk image or from a build folder, and never on Linux,
// where the package manager does it.
bool canInstall();
// Starts what replaces the app with the downloaded file. It waits until this app has closed, and starts the new version if
// `again`. Returns false when it could not be started.
bool startInstall(const std::string& file, const std::string& version, bool again);
// Whether that is still at work. folder: the one of the downloaded file. macOS only: on Windows the installer shows itself.
bool installing(const std::string& folder);
// The installer sees by this that the app is running. Windows only.
void showThatItRuns();

} // namespace framaleon::live
