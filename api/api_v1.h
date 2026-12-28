#pragma once

/* ViriDrop API v1: a small, readable JSON API at /api/v1/ beside the OpenSprinkler commands
 * (which stay unchanged). Spec: docs/api-v1.md. Helpers: api/api_v1_util.h.
 *
 * Authorization: a guest code (token) in "Authorization: Bearer <code>" or ?token=<code>.
 * The owner's password is not accepted here. */

#include "OpenThingsFramework.h"

/** Answers the request if its path is under /api/v1 (returns true); otherwise returns false
 *  and leaves the request to the caller. */
bool api_v1_handle(const OTF::Request& req, OTF::Response& res);
