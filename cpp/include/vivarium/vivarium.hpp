/// @file vivarium.hpp
/// @brief Umbrella header exposing the complete public Vivarium C++20 SDK API.
/// @details Includes contract definitions, JSON serialization, schema modeling, Python SDK code
/// generation, shared-memory tensor references and arenas, dispatching, process supervision,
/// session discovery, error types, and the out-of-process JSON-RPC host.

#pragma once

#include "vivarium/contract.hpp"
#include "vivarium/discovery.hpp"
#include "vivarium/dispatcher.hpp"
#include "vivarium/errors.hpp"
#include "vivarium/host.hpp"
#include "vivarium/json.hpp"
#include "vivarium/schema.hpp"
#include "vivarium/sdk_emitter.hpp"
#include "vivarium/shared_memory.hpp"
#include "vivarium/supervision.hpp"
#include "vivarium/tensor_ref.hpp"
