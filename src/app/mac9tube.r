/* Mac9Tube resources: memory partition, menus, alerts. */
#include "Processes.r"
#include "Menus.r"
#include "Dialogs.r"
#include "Finder.r"

resource 'SIZE' (-1) {
	reserved,
	acceptSuspendResumeEvents,
	reserved,
	canBackground,
	doesActivateOnFGSwitch,
	backgroundAndForeground,
	dontGetFrontClicks,
	ignoreChildDiedEvents,
	is32BitCompatible,
	isHighLevelEventAware,
	onlyLocalHLEvents,
	notStationeryAware,
	dontUseTextEditServices,
	reserved,
	reserved,
	reserved,
	48 * 1024 * 1024,
	12 * 1024 * 1024
};

resource 'MBAR' (128) {
	{ 128, 129, 130, 132, 133 }
};

resource 'MENU' (128) {
	128, textMenuProc, 0x7FFFFFFD, enabled, apple,
	{
		"About Mac9Tube...", noIcon, noKey, noMark, plain;
		"-", noIcon, noKey, noMark, plain
	}
};

resource 'MENU' (129) {
	129, textMenuProc, allEnabled, enabled, "File",
	{
		"Search / URL...", noIcon, "L", noMark, plain;
		"Save Movie...", noIcon, "S", noMark, plain;
		"-", noIcon, noKey, noMark, plain;
		"Stop", noIcon, ".", noMark, plain;
		"Previous Track", noIcon, "[", noMark, plain;
		"Next Track", noIcon, "]", noMark, plain;
		"Fullscreen", noIcon, "F", noMark, plain;
		"Stream Info...", noIcon, "I", noMark, plain;
		"-", noIcon, noKey, noMark, plain;
		"Preferences...", noIcon, ",", noMark, plain;
		"Check for Updates...", noIcon, "U", noMark, plain;
		"Install Recordilla...", noIcon, noKey, noMark, plain;
		"-", noIcon, noKey, noMark, plain;
		"Quit", noIcon, "Q", noMark, plain
	}
};

resource 'MENU' (130) {
	130, textMenuProc, allEnabled, enabled, "Edit",
	{
		"Cut", noIcon, "X", noMark, plain;
		"Copy", noIcon, "C", noMark, plain;
		"Paste", noIcon, "V", noMark, plain;
		"Clear", noIcon, noKey, noMark, plain;
		"-", noIcon, noKey, noMark, plain;
		"Select All", noIcon, "A", noMark, plain
	}
};

/* 131: Video resolution popup menu in Preferences */
resource 'MENU' (131) {
	131, textMenuProc, allEnabled, enabled, "Resolution",
	{
		"144p", noIcon, noKey, noMark, plain;
		"240p", noIcon, noKey, noMark, plain;
		"360p (Muxed)", noIcon, noKey, noMark, plain;
		"480p", noIcon, noKey, noMark, plain;
		"720p", noIcon, noKey, noMark, plain
	}
};

/* 132: Options menu in menu bar */
resource 'MENU' (132) {
	132, textMenuProc, allEnabled, enabled, "Options",
	{
		"Audio Only (M4A)", noIcon, noKey, noMark, plain;
		"Video (MP4)", noIcon, noKey, noMark, plain;
		"-", noIcon, noKey, noMark, plain;
		"144p", noIcon, noKey, noMark, plain;
		"240p", noIcon, noKey, noMark, plain;
		"360p (Muxed)", noIcon, noKey, noMark, plain;
		"480p", noIcon, noKey, noMark, plain;
		"720p", noIcon, noKey, noMark, plain;
		"-", noIcon, noKey, noMark, plain;
		"Fullscreen Video", noIcon, noKey, noMark, plain;
		"Auto-Play Next", noIcon, noKey, noMark, plain;
		"Download Full Video (RAM)", noIcon, noKey, noMark, plain;
		"Use Recordilla Player", noIcon, noKey, noMark, plain;
		"Low Bandwidth Audio (Opus)", noIcon, noKey, noMark, plain;
		"-", noIcon, noKey, noMark, plain;
		"Grid View (Previews)", noIcon, "G", noMark, plain;
		"VSync (Tear-Free)", noIcon, noKey, noMark, plain
	}
};

/* 133: Debug menu in menu bar */
resource 'MENU' (133) {
	133, textMenuProc, allEnabled, enabled, "Debug",
	{
		"Show Debug Log...", noIcon, "D", noMark, plain;
		"Verbose Logging", noIcon, noKey, noMark, plain;
		"Live HTTP Logs (Port 8099)", noIcon, noKey, noMark, plain;
		"-", noIcon, noKey, noMark, plain;
		"Network & Memory Snapshot", noIcon, noKey, noMark, plain;
		"Stream & Player State", noIcon, noKey, noMark, plain;
		"HTTP Header Tracing", noIcon, noKey, noMark, plain;
		"Disable AltiVec (Scalar H.264)", noIcon, noKey, noMark, plain;
		"-", noIcon, noKey, noMark, plain;
		"Client: Auto (Default)", noIcon, noKey, noMark, plain;
		"Client: IOS_PRODUCER (Seek-Safe)", noIcon, noKey, noMark, plain;
		"Client: VISIONOS 1.00 (Opus)", noIcon, noKey, noMark, plain;
		"Client: ANDROID (360p Muxed)", noIcon, noKey, noMark, plain;
		"-", noIcon, noKey, noMark, plain;
		"Retry Stream via IOS_PRODUCER", noIcon, noKey, noMark, plain;
		"Close Idle Connections", noIcon, noKey, noMark, plain;
		"Clear DNS Cache", noIcon, noKey, noMark, plain;
		"Clear Thumbnail Cache", noIcon, noKey, noMark, plain;
		"-", noIcon, noKey, noMark, plain;
		"Copy Debug Report", noIcon, noKey, noMark, plain;
		"Save Debug Log...", noIcon, noKey, noMark, plain;
		"Clear Debug Log", noIcon, noKey, noMark, plain
	}
};

/* 130: out of memory */
resource 'ALRT' (130) {
	{0, 0, 110, 360}, 130,
	{
		OK, visible, sound1;
		OK, visible, sound1;
		OK, visible, sound1;
		OK, visible, sound1
	},
	alertPositionMainScreen
};

resource 'DITL' (130) {
	{
		{78, 278, 98, 346}, Button { enabled, "Quit" };
		{12, 70, 70, 346}, StaticText { disabled,
			"Mac9Tube ran out of memory (^0 bytes requested) and has to quit. "
			"Give it a larger partition in the Finder's Get Info window." }
	}
};

/* 132: error alert */
resource 'ALRT' (132) {
	{0, 0, 108, 380}, 132,
	{
		OK, visible, sound1;
		OK, visible, sound1;
		OK, visible, sound1;
		OK, visible, sound1
	},
	alertPositionMainScreen
};

resource 'DITL' (132) {
	{
		{74, 296, 94, 364}, Button { enabled, "OK" };
		{12, 70, 64, 364}, StaticText { disabled, "^0" }
	}
};

/* 137: info note */
resource 'ALRT' (137) {
	{0, 0, 120, 390}, 137,
	{
		OK, visible, sound1;
		OK, visible, sound1;
		OK, visible, sound1;
		OK, visible, sound1
	},
	alertPositionMainScreen
};

resource 'DITL' (137) {
	{
		{86, 306, 106, 374}, Button { enabled, "OK" };
		{12, 70, 32, 374}, StaticText { disabled, "^0" };
		{36, 70, 78, 374}, StaticText { disabled, "^1" }
	}
};

/* 138: About Mac9Tube */
resource 'ALRT' (138) {
	{0, 0, 146, 400}, 138,
	{
		OK, visible, silent;
		OK, visible, silent;
		OK, visible, silent;
		OK, visible, silent
	},
	alertPositionMainScreen
};

resource 'DITL' (138) {
	{
		{112, 316, 132, 384}, Button { enabled, "OK" };
		{14, 72, 34, 384}, StaticText { disabled, "Mac9Tube ^0" };
		{38, 72, 104, 384}, StaticText { disabled,
			"YouTube audio and video for Mac OS 9.\r"
			"Plays M4A and MP4 in QuickTime 6." }
	}
};

/* 139: Update Available confirmation (1 = Update, 2 = Later) */
resource 'ALRT' (139) {
	{0, 0, 152, 420}, 139,
	{
		OK, visible, sound1;
		OK, visible, sound1;
		OK, visible, sound1;
		OK, visible, sound1
	},
	alertPositionMainScreen
};

resource 'DITL' (139) {
	{
		{118, 326, 138, 404}, Button { enabled, "Update" };
		{118, 240, 138, 316}, Button { enabled, "Later" };
		{12, 70, 52, 404}, StaticText { disabled, "^0" };
		{56, 70, 110, 404}, StaticText { disabled, "^1" }
	}
};

/* 140: Recordilla Not Installed prompt (1 = Install, 2 = Later) */
resource 'ALRT' (140) {
	{0, 0, 144, 420}, 140,
	{
		OK, visible, sound1;
		OK, visible, sound1;
		OK, visible, sound1;
		OK, visible, sound1
	},
	alertPositionMainScreen
};

resource 'DITL' (140) {
	{
		{110, 326, 130, 404}, Button { enabled, "Install" };
		{110, 240, 130, 316}, Button { enabled, "Later" };
		{14, 70, 36, 404}, StaticText { disabled, "^0" };
		{42, 70, 100, 404}, StaticText { disabled, "^1" }
	}
};
