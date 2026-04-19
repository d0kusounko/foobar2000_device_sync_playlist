#include "stdafx.h"

DECLARE_COMPONENT_VERSION(
    "Device Sync Playlist",
    "1.0.0",
    "Syncs foobar2000 playlists to external devices.\n"
    "Supports custom encoder commands, ReplayGain processing, and caching.\n"
    "\n"
    "Usage: File -> Sync Playlist -> [preset name]\n"
    "\n"
    "Encoder command placeholders:\n"
    "  %sr%  - sample rate (Hz)\n"
    "  %ch%  - number of channels\n"
    "  %bps% - bits per sample\n"
    "  %in%  - input raw PCM file path\n"
    "  %out% - output file path\n"
);

VALIDATE_COMPONENT_FILENAME("foo_device_sync_playlist.dll");

FOOBAR2000_IMPLEMENT_CFG_VAR_DOWNGRADE;

