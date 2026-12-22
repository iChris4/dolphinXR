// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include <string>
#include <string_view>
#include <vector>

#include "DiscIO/Enums.h"
#include "VideoCommon/VR/HeadsetRuntime.h"
#include "VideoCommon/VR/VRLibraryModel.h"

using namespace VR::Library;

namespace
{
Game MakeGame(std::string title, std::string path = "")
{
  Game game;
  game.path = std::move(path);
  game.title = std::move(title);
  return game;
}

// Ten pixels a character, of any size.
float Measure(std::string_view text)
{
  float width = 0.0f;
  for (const char c : text)
  {
    if ((static_cast<unsigned char>(c) & 0xC0) != 0x80)
      width += 10.0f;
  }
  return width;
}

using Lines = std::vector<std::string>;
}  // namespace

TEST(VRLibraryModel, TabsAsOnQuest)
{
  EXPECT_EQ(GetTabForPlatform(DiscIO::Platform::GameCubeDisc), Tab::GameCube);
  EXPECT_EQ(GetTabForPlatform(DiscIO::Platform::Triforce), Tab::GameCube);
  EXPECT_EQ(GetTabForPlatform(DiscIO::Platform::WiiDisc), Tab::Wii);
  EXPECT_EQ(GetTabForPlatform(DiscIO::Platform::WiiWAD), Tab::WiiWare);
  EXPECT_EQ(GetTabForPlatform(DiscIO::Platform::ELFOrDOL), Tab::WiiWare);
}

TEST(VRLibraryModel, SortsWithoutCaseAndNumbersByValue)
{
  std::vector<Game> games{MakeGame("Mario Party 10"), MakeGame("mario party 9"),
                          MakeGame("Zelda"),          MakeGame("Mario Party 07"),
                          MakeGame("Mario Party"),    MakeGame("F-Zero GX"),
                          MakeGame("Same", "b"),      MakeGame("Same", "a")};
  SortGames(&games);
  std::vector<std::string> titles;
  for (const Game& game : games)
    titles.push_back(game.title);
  EXPECT_EQ(titles,
            (std::vector<std::string>{"F-Zero GX", "Mario Party", "Mario Party 07", "mario party 9",
                                      "Mario Party 10", "Same", "Same", "Zelda"}));
  EXPECT_EQ(games[5].path, "a");
  EXPECT_EQ(games[6].path, "b");
  EXPECT_TRUE(CompareTitles("Disc 1", "disc 01") == 0);
  EXPECT_TRUE(CompareTitles("Game", "Game (Disc 2)") < 0);
}

TEST(VRLibraryModel, ShowsATabWithGames)
{
  Content content;
  EXPECT_EQ(GetTabToShow(content, Tab::Wii), Tab::Wii);
  EXPECT_EQ(GetTabToShow(content, Tab::WiiWare), Tab::GameCube);
  EXPECT_EQ(GetTabToShow(content, Tab::Controls), Tab::Controls);
  EXPECT_FALSE(IsTabShown(content, Tab::WiiWare));

  content.games[1].push_back(MakeGame("Wii game"));
  EXPECT_EQ(GetTabToShow(content, Tab::GameCube), Tab::Wii);
  EXPECT_EQ(GetTabToShow(content, Tab::Settings), Tab::Settings);

  content.games[2].push_back(MakeGame("Homebrew"));
  EXPECT_TRUE(IsTabShown(content, Tab::WiiWare));
  EXPECT_EQ(GetTabToShow(content, Tab::WiiWare), Tab::WiiWare);
  EXPECT_EQ(content.GetGameCount(), 2u);
}

TEST(VRLibraryModel, WrapsTitles)
{
  EXPECT_EQ(WrapText("Short", 100.0f, 2, Measure), Lines{"Short"});
  EXPECT_EQ(WrapText("Super Mario Sunshine", 120.0f, 2, Measure),
            (Lines{"Super Mario", "Sunshine"}));
  EXPECT_EQ(WrapText("The Legend of Zelda: Twilight Princess", 120.0f, 2, Measure),
            (Lines{"The Legend", "of Zelda:..."}));
  // A word too long for a line breaks inside, and never inside a character.
  EXPECT_EQ(WrapText("Supercalifragilistic", 100.0f, 3, Measure),
            (Lines{"Supercalif", "ragilistic"}));
  EXPECT_EQ(WrapText("ゼルダの伝説", 30.0f, 2, Measure), (Lines{"ゼルダ", "の伝説"}));
  EXPECT_EQ(WrapText("  ", 100.0f, 2, Measure), Lines{});
  EXPECT_EQ(WrapText("Exactly it", 100.0f, 1, Measure), Lines{"Exactly it"});
  EXPECT_EQ(WrapText("Exactly it!", 100.0f, 1, Measure), Lines{"Exactly..."});
  // No room at all still ends.
  EXPECT_EQ(WrapText("ab", 1.0f, 2, Measure), (Lines{"a", "b"}));
}

TEST(VRLibraryModel, FindsTheScriptsOfTitles)
{
  const auto find = [](std::string_view text) {
    Scripts scripts;
    FindScripts(text, &scripts);
    return scripts;
  };
  EXPECT_EQ(find("Pokémon Colosseum™"), Scripts{});
  EXPECT_EQ(find("ゼルダの伝説"), (Scripts{.japanese = true}));
  EXPECT_EQ(find("한글"), (Scripts{.korean = true}));
  EXPECT_EQ(find("三国"), (Scripts{.japanese = true, .chinese = true}));
}

TEST(VRLibraryModel, ShrinksBigPictures)
{
  // Left half black, right half white, opaque.
  std::vector<u8> pixels;
  for (int i = 0; i < 8 * 4; ++i)
  {
    const u8 value = i % 8 < 4 ? 0 : 255;
    pixels.insert(pixels.end(), {value, value, value, 255});
  }
  u32 width = 8;
  u32 height = 4;
  EXPECT_FALSE(ShrinkPixels(&pixels, &width, &height, 8));
  EXPECT_TRUE(ShrinkPixels(&pixels, &width, &height, 2));
  EXPECT_EQ(width, 2u);
  EXPECT_EQ(height, 1u);
  EXPECT_EQ(pixels, (std::vector<u8>{0, 0, 0, 255, 255, 255, 255, 255}));
}

TEST(VRLibraryModel, GridPlacesCards)
{
  // Seven columns of 200 with gaps of 20.
  const Grid grid(7 * 200.0f + 6 * 20.0f + 5.0f, 200.0f, 20.0f, 80.0f);
  EXPECT_EQ(grid.GetColumns(), 7);
  EXPECT_FLOAT_EQ(grid.GetRowHeight(), 280.0f + 80.0f + 20.0f);
  EXPECT_FLOAT_EQ(grid.GetContentHeight(0), 0.0f);
  EXPECT_FLOAT_EQ(grid.GetContentHeight(7), 380.0f);
  EXPECT_FLOAT_EQ(grid.GetContentHeight(8), 760.0f);

  const Rect cover = grid.GetCover(9);
  EXPECT_FLOAT_EQ(cover.x, 440.0f);
  EXPECT_FLOAT_EQ(cover.y, 380.0f);
  EXPECT_FLOAT_EQ(cover.width, 200.0f);
  EXPECT_FLOAT_EQ(cover.height, 280.0f);

  EXPECT_EQ(grid.GetCardAt(450.0f, 390.0f, 20), 9u);
  // On its text, in the gaps, beside the grid, and past the last card.
  EXPECT_EQ(grid.GetCardAt(450.0f, 730.0f, 20), 9u);
  EXPECT_FALSE(grid.GetCardAt(450.0f, 750.0f, 20));
  EXPECT_FALSE(grid.GetCardAt(430.0f, 390.0f, 20));
  EXPECT_FALSE(grid.GetCardAt(1541.0f, 390.0f, 20));
  EXPECT_FALSE(grid.GetCardAt(-1.0f, 390.0f, 20));
  EXPECT_FALSE(grid.GetCardAt(450.0f, 390.0f, 9));

  const Grid::Range range = grid.GetCardsBetween(379.0f, 381.0f, 10);
  EXPECT_EQ(range.begin, 0u);
  EXPECT_EQ(range.end, 10u);
  const Grid::Range past = grid.GetCardsBetween(5000.0f, 6000.0f, 10);
  EXPECT_EQ(past.begin, past.end);
  const Grid::Range before = grid.GetCardsBetween(-900.0f, -10.0f, 10);
  EXPECT_EQ(before.begin, before.end);
}

TEST(VRLibraryModel, ClickOrDrag)
{
  Scroller scroller;
  scroller.SetEnd(1000.0f);
  scroller.Scroll(500.0f);

  // A wobbling laser still clicks.
  scroller.Press(100.0f, 100.0f);
  scroller.Move(110.0f, 90.0f, 0.01f);
  EXPECT_FLOAT_EQ(scroller.Get(), 500.0f);
  EXPECT_TRUE(scroller.Release());
  EXPECT_FALSE(scroller.Release());

  // A drag scrolls and is no click, even when it comes back to where it began.
  scroller.Press(100.0f, 100.0f);
  scroller.Move(100.0f, 60.0f, 0.01f);
  EXPECT_FLOAT_EQ(scroller.Get(), 500.0f);
  scroller.Move(100.0f, 30.0f, 0.01f);
  EXPECT_FLOAT_EQ(scroller.Get(), 530.0f);
  scroller.Move(100.0f, 100.0f, 0.01f);
  EXPECT_FLOAT_EQ(scroller.Get(), 460.0f);
  EXPECT_TRUE(scroller.IsDragging());
  EXPECT_FALSE(scroller.Release());

  // So is a sideways one, across cards.
  scroller.Update(10.0f);
  scroller.Press(100.0f, 100.0f);
  scroller.Move(200.0f, 100.0f, 0.01f);
  EXPECT_FALSE(scroller.Release());
}

TEST(VRLibraryModel, ScrollsOnAfterADragAndStopsAtTheEnds)
{
  Scroller scroller;
  scroller.SetEnd(100000.0f);
  scroller.Set(50000.0f);
  scroller.Press(0.0f, 1000.0f);
  for (int i = 1; i <= 30; ++i)
    scroller.Move(0.0f, 1000.0f - 20.0f * static_cast<float>(i), 0.01f);
  scroller.Release();
  const float released = scroller.Get();
  for (int i = 0; i < 10; ++i)
    scroller.Update(0.01f);
  EXPECT_GT(scroller.Get(), released + 100.0f);

  // A press stops it, and is no click.
  scroller.Press(0.0f, 0.0f);
  const float stopped = scroller.Get();
  scroller.Update(0.1f);
  EXPECT_FLOAT_EQ(scroller.Get(), stopped);
  EXPECT_FALSE(scroller.Release());
  scroller.Update(0.1f);
  EXPECT_FLOAT_EQ(scroller.Get(), stopped);

  scroller.Scroll(1e9f);
  EXPECT_FLOAT_EQ(scroller.Get(), 100000.0f);
  scroller.SetEnd(10.0f);
  EXPECT_FLOAT_EQ(scroller.Get(), 10.0f);
  scroller.SetEnd(-5.0f);
  EXPECT_FLOAT_EQ(scroller.Get(), 0.0f);
}

TEST(VRHeadsetRuntime, SteamVRIsKnownByItsManifest)
{
  EXPECT_TRUE(VR::IsSteamVRManifest(
      "C:\\Program Files (x86)\\Steam\\steamapps\\common\\SteamVR\\steamxr_win64.json"));
  EXPECT_TRUE(VR::IsSteamVRManifest("D:/SteamLibrary/SteamVR/SteamXR_Win64.json"));
  // Another runtime, installed in a folder of Steam's.
  EXPECT_FALSE(VR::IsSteamVRManifest("C:\\Steam\\steamapps\\common\\Other\\openxr.json"));
  EXPECT_FALSE(
      VR::IsSteamVRManifest("C:\\Program Files\\Virtual Desktop Streamer\\OpenXR\\virtualdesktop"
                            "-openxr.json"));
  EXPECT_FALSE(VR::IsSteamVRManifest(""));
}
