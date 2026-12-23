// Copyright (c) Microsoft Corporation.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once
//---------------------------------------------------------------------------------------------------------------------
#include <cstdint>
//---------------------------------------------------------------------------------------------------------------------
namespace connectionutils
{
    // Calculate a per-IO timeout by scaling with IO size, clamped to [minMillis, maxMillis].
    // millisPerMB   - additional milliseconds allowed per megabyte of IO.
    // minMillis     - lower bound (returned for very small IOs).
    // maxMillis     - upper bound (returned for very large IOs).
    inline uint64_t CalcIoTimeoutMillis(uint64_t ioSizeInBytes,
                                        uint64_t millisPerMB,
                                        uint64_t minMillis,
                                        uint64_t maxMillis)
    {
        constexpr uint64_t ONE_MB = 1048576;
        const uint64_t sizeInMB = ioSizeInBytes / ONE_MB;
        if (millisPerMB != 0 && sizeInMB > maxMillis / millisPerMB)
        {
            return maxMillis;
        }
        uint64_t t = sizeInMB * millisPerMB;
        if (t < minMillis) t = minMillis;
        if (t > maxMillis) t = maxMillis;
        return t;
    }
}
//---------------------------------------------------------------------------------------------------------------------
