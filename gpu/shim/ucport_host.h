// SPDX-License-Identifier: GPL-2.0-or-later
// ucport: from dw8xl-pc-port 247cfb5 / de32d35 / de41c12 (sanctuary_host.h there): presentation
// switches and the other programs on this computer that presentation adapts to.
#pragma once

namespace UcHost {
/// RivaTuner Statistics Server is running. Its on-screen display, drawn when a frame is
/// presented, showed on only some frames while presents went to a queue of their own
/// (dw8xl-pc-port): presents stay on the graphics queue then.
bool RtssRunning();
/// ReShade's Vulkan layer is loaded in this process. It crashed in the NVIDIA driver on the first
/// present to a second queue (dw8xl-pc-port GitHub #28): presents stay on the graphics queue.
bool ReshadeLoaded();

/// UC_PRESENT_QUEUE=1: presents go to a queue of their own (the graphics family's third queue;
/// the second one is the readback queue), so a vkQueuePresentKHR that blocks does not hold the
/// game's submissions (Scheduler::submit_mutex). Off by default.
bool PresentQueueWanted();
/// UC_NO_EXCLUSIVE_FULLSCREEN=1: swapchains carry VK_EXT_full_screen_exclusive set to disallowed,
/// so the driver does not turn the screen-covering borderless window into exclusive fullscreen
/// (mode switches, black screens on Alt+Tab). Off by default.
bool NoExclusiveFullscreen();
/// UC_ACQUIRE_FENCE=1: the present thread waits on the CPU until the acquired swapchain image is
/// really free before it submits the blit, so a blit waiting for the display never holds the
/// graphics queue. UC_ACQUIRE_EARLY=1 implies it. Off by default.
bool AcquireFence();
/// UC_ACQUIRE_EARLY=1: right after a present the next image is acquired with a zero timeout, so
/// the next frame usually finds it acquired already (and its fence signaled). Off by default.
bool AcquireEarly();
} // namespace UcHost
