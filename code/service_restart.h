#pragma once

namespace mandeye
{
//! Restart the whole controller service (HTTP /trig/restart).
//! Returns at once; a detached thread waits a moment so the HTTP reply can go out, then terminates the
//! process with a non-zero code. systemd (Restart=always in mandeye_controller.service) starts it again.
//! It does not wait for a running scan: data not yet saved is lost.
void RequestServiceRestart();
} // namespace mandeye
