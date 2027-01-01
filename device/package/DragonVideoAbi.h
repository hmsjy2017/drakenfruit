// SPDX-License-Identifier: BSD-2-Clause-Patent
// Between the decoder driver (DragonVideo.cpp) and the VideoToolbox plug-in (video/). A connection is one session of the decoder.
#pragma once
#define DRAGON_VIDEO_MAPPINGS 96
enum {
  DragonVideoMap,        // address and size, multiples of 4 KiB -> address for the decoder
  DragonVideoUnmap,      // address for the decoder
  DragonVideoSend,       // one HFI message; the driver fills in the session
  DragonVideoReceive,    // milliseconds to wait -> one HFI message, up to 1024 bytes
};
