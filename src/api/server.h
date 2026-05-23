// shadingway/src/api/server.h
//
// HTTP introspection + control surface. Loopback-only by default.
// Organised by aggregate; ~20 endpoints per ADR 0002.

#pragma once

namespace shadingway::api {

// Start the loopback server on 127.0.0.1:48756. No-op if already running.
void start();

// Stop the server. Joins the listener thread.
void stop();

} // namespace shadingway::api
