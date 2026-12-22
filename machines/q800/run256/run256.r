/* Run in 256 Colors */
#include "Processes.r"
#include "Finder.r"
#include "icons.r"

/*
 * target.r, made by build.sh: 'STR ' 128, the application started on a
 * double-click, in the same folder, and 'STR ' 129, the depth in bits
 */
#include "target.r"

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
	64 * 1024,
	64 * 1024
};

resource 'BNDL' (128) {
	'R256', 0,
	{
		'ICN#', { 0, 128 },
		'FREF', { 0, 128, 1, 129 }
	}
};

resource 'FREF' (128) {
	'APPL', 0, ""
};

/* Files dropped on it: it takes only applications */
resource 'FREF' (129) {
	'****', 0, ""
};

data 'R256' (0) {
	$"00"
};

resource 'vers' (1) {
	0x01, 0x10, release, 0x00, verUS,
	"1.1",
	"1.1, LEMU (github.com/tenox7/lemu)"
};
