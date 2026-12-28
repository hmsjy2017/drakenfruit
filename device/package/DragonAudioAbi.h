// SPDX-License-Identifier: BSD-2-Clause-Patent
// Memory shared by the DragonAudio driver and the CoreAudio plug-in (audio/): a control page and a ring of 16-bit stereo frames, 48 kHz.
// DSP reads straight from the ring, and writes the microphone to it. The plug-in writes no closer than DRAGON_AUDIO_SAFETY frames to the current position.
#pragma once
#include <stdint.h>
#define DRAGON_AUDIO_CLASS "DragonAudio"
#define DRAGON_AUDIO_PERIOD 480u                          // 10 ms
#define DRAGON_AUDIO_FRAMES (32u * DRAGON_AUDIO_PERIOD)   // 320 ms
#define DRAGON_AUDIO_QUEUED 3u                            // periods held by DSP
#define DRAGON_AUDIO_SAFETY ((DRAGON_AUDIO_QUEUED + 1) * DRAGON_AUDIO_PERIOD)
#define DRAGON_AUDIO_MICROPHONE 3u                       // number of the only input
#define DRAGON_AUDIO_RING 16384u                          // ring offset
#define DRAGON_AUDIO_BYTES (DRAGON_AUDIO_RING + 65536u)
struct DragonAudioShared {
  volatile uint32_t sequence, running;                    // odd number: the timestamp is being updated
  volatile uint64_t sample, host;                         // frame that starts the lap and the time the DSP reached it
  volatile uint32_t present;                              // something is connected; a change comes with a message to the clients of the service
};
#define DRAGON_BUTTON 16u                                  // message of the platform expert: + 1 play, 2 voice, 3 volume up, 4 volume down (clicks), 5 power down, 6 power up
enum { DragonAudioStart, DragonAudioStop };
