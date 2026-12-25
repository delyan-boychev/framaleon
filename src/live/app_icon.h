// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

struct SDL_Window;

namespace framaleon::live {

// Gives the window Framaleon's icon, which the taskbar or the Dock shows too. Windows takes it from the program itself.
void setAppIcon(SDL_Window* window);

} // namespace framaleon::live
