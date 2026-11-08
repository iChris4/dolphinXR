// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include <vector>

#include "VideoCommon/VR/InterpolationCameraSource.h"

namespace Source = VR::InterpolationCameraSource;

namespace
{
Source::View ViewAt(float z)
{
  return {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, z};
}
}  // namespace

TEST(InterpolationCameraSource, KeepsTheLastFieldsInOrder)
{
  Source::Publish(std::nullopt);
  EXPECT_TRUE(Source::GetRecent().empty());

  Source::Publish(ViewAt(1));
  Source::Publish(ViewAt(2));
  // The same view again (a game drawing every other field): one entry.
  Source::Publish(ViewAt(2));
  Source::Publish(ViewAt(3));
  EXPECT_EQ(Source::GetRecent(), (std::vector<Source::View>{ViewAt(1), ViewAt(2), ViewAt(3)}));

  // The oldest go first.
  for (int i = 4; i <= 40; ++i)
    Source::Publish(ViewAt(static_cast<float>(i)));
  const std::vector<Source::View> recent = Source::GetRecent();
  ASSERT_EQ(recent.size(), 16u);
  EXPECT_EQ(recent.front(), ViewAt(25));
  EXPECT_EQ(recent.back(), ViewAt(40));

  // A field without a view drops them all.
  Source::Publish(std::nullopt);
  EXPECT_TRUE(Source::GetRecent().empty());
}
