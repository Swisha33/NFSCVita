// Setting racing_resolution (widescreen.cpp): the size races are drawn at.
#pragma once

namespace nfsc
{

enum RacingResolution { Racing640x480, Racing960x544, RacingManual };

int racingResolutionMode();

const unsigned RacingResolutionOption = 0x00a65388;    // the Video menu's index (g_RacingResolution)
const unsigned VideoChangeRequest = 0x00ab0b25;        // byte: the main loop applies the video options (00731211)

}
