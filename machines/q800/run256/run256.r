/* Run in 256 Colors */
#include "Processes.r"
#include "Finder.r"
#include "icons.r"

/* The application started on a double-click, in the same folder */
resource 'STR ' (128) {
	"Pirates! Gold"
};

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
	0x01, 0x00, release, 0x00, verUS,
	"1.0",
	"1.0, LEMU (github.com/tenox7/lemu)"
};
