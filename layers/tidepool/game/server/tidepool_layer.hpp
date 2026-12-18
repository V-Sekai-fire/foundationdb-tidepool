/*
 * tidepool_layer.hpp
 *
 * This source file is part of the FoundationDB open source project
 *
 * Copyright 2013-2026 Apple Inc. and the FoundationDB project authors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// Tidepool is a FoundationDB layer: the world's rows are the database, and the game is a role that reads
// and writes them. fdbserver runs it with `-r tidepool`.
#pragma once

#include "flow/flow.h"

#include <string>

namespace tidepool {

// The role. It runs until the process stops, so the future it returns never completes.
//
// The role's own options are read from the command line fdbserver was started with, spelled as they were
// for the standalone server: --port, --ports, --data, --terrain, --proc, --nproc, --no-relay and
// --trace-directory. clusterFile is the connection file fdbserver was given; the world's rows are opened
// on the network thread, once the caller's loop is pumping.
Future<Void> run(int argc, char** argv, const std::string& clusterFile);

} // namespace tidepool
