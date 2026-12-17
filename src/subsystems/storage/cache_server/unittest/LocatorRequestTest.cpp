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
//---------------------------------------------------------------------------------------------------------------------
#include <gtest/gtest.h>

#include "ILocatorIndex.h"

class RegistrationGenerationPeer : public kvclient::ILocatorIndex
{
  public:
    using ILocatorIndex::NewRegistrationGeneration;
};

TEST(RegistrationGenerationTest, WrapsWithoutThrowingOrReturningZero)
{
    std::atomic<uint64_t> sequence{UINT64_MAX - 2};
    EXPECT_EQ(RegistrationGenerationPeer::NewRegistrationGeneration(sequence), UINT64_MAX - 1);
    EXPECT_EQ(RegistrationGenerationPeer::NewRegistrationGeneration(sequence), UINT64_MAX);
    EXPECT_EQ(RegistrationGenerationPeer::NewRegistrationGeneration(sequence), 1u);
    EXPECT_EQ(RegistrationGenerationPeer::NewRegistrationGeneration(sequence), 2u);
}
