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

#include "Constants.h"
#include "Utils.h"
#include <gtest/gtest.h>
#include <climits>
#include <cstdio>
#include <string>
//---------------------------------------------------------------------------------------------------------------------
// Every byte, including bytes >= 0x80, must encode to exactly two lowercase hex digits, whatever the signedness of
// char on the platform.
TEST(UtilsTest, FileNameEncodeEncodesEachByteAsTwoHexDigits)
{
    for (unsigned int byte = 0; byte <= 0xff; byte++)
    {
        char expected[3];
        std::snprintf(expected, sizeof(expected), "%02x", byte);

        EXPECT_EQ(expected, FileNameEncode(std::string(1, static_cast<char>(byte)))) << "byte: " << byte;
    }
}
//---------------------------------------------------------------------------------------------------------------------
TEST(UtilsTest, FileNameEncodeEncodesUtf8Name)
{
    // "café" in UTF-8
    EXPECT_EQ("636166c3a9", FileNameEncode("caf\xc3\xa9"));
}
//---------------------------------------------------------------------------------------------------------------------
// The encoded name is used as one path component of the cache file, so a name at the upload length limit must
// still fit in NAME_MAX after encoding.
TEST(UtilsTest, FileNameEncodeOfLongestNameFitsInOnePathComponent)
{
    const size_t longestName = static_cast<size_t>(UPLOAD_FILENAME_LIMIT);
    const std::string encoded = FileNameEncode(std::string(longestName, '\xff'));

    EXPECT_EQ(2 * longestName, encoded.size());
    EXPECT_LE(encoded.size(), static_cast<size_t>(NAME_MAX));
}
