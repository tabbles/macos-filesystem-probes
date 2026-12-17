#!/bin/bash
# Prints the OS, architecture, SDK and toolchain of this Mac, and the public SDK
# declarations the probe relies on. Read-only. Fails anywhere but Darwin arm64.
set -euo pipefail

os=$(uname -s); arch=$(uname -m)
echo "uname: $os $arch"
if [ "$os" != Darwin ] || [ "$arch" != arm64 ]; then
  echo "FAIL: this qualification must run on Darwin arm64" >&2
  exit 1
fi
sw_vers
echo "kernel: $(uname -r)"
echo "translated: $(sysctl -n sysctl.proc_translated 2>/dev/null || echo n/a)"
echo "cpu: $(sysctl -n machdep.cpu.brand_string), $(sysctl -n hw.ncpu) cores, $(( $(sysctl -n hw.memsize) / 1048576 )) MiB"
echo "sdk: $(xcrun --show-sdk-version) ($(xcrun --show-sdk-build-version))"
xcrun clang --version | head -2
df -h /System/Volumes/Data | awk '{print $2, $4}'

if [ "${1:-}" = --declarations ]; then
  inc=$(xcrun --show-sdk-path)/usr/include
  fse=$(xcrun --show-sdk-path)/System/Library/Frameworks/CoreServices.framework/Frameworks/FSEvents.framework/Headers/FSEvents.h
  echo "== sys/attr.h"
  grep -nE '#define[[:space:]]+(ATTR_(CMN|FILE|DIR|CMNEXT|BULK|VOL)_[A-Z_]+|FSOPT_[A-Z_]+|VOL_CAP_(FMT|INT)_[A-Z_0-9]+)' "$inc/sys/attr.h"
  echo "== sys/stat.h"
  grep -nE 'st_gen|st_birthtimespec|st_ino|SF_DATALESS|UF_TRACKED|UF_DATAVAULT' "$inc/sys/stat.h"
  echo "== sys/stdio.h"
  grep -nE 'RENAME_|renameat' "$inc/sys/stdio.h"
  echo "== sys/xattr.h"
  grep -nE 'XATTR_|xattr\(' "$inc/sys/xattr.h"
  echo "== sys/fcntl.h"
  grep -nE 'O_(NOFOLLOW|SYMLINK|EVTONLY|RESOLVE|UNIQUE)[A-Z_]*|F_(FULLFSYNC|BARRIERFSYNC|GETPATH)[A-Z_]*|AT_(RESOLVE|SYMLINK|FDONLY|UNIQUE)[A-Z_]*' "$inc/sys/fcntl.h"
  echo "== sys/fsgetpath.h, sys/clonefile.h"
  grep -nE 'fsgetpath|openbyid|clonefile' "$inc/sys/fsgetpath.h" "$inc/sys/clonefile.h" | sed "s|$inc/||"
  echo "== FSEvents.h"
  grep -nE 'kFSEventStream(Event|Create)Flag[A-Za-z]+ *=|^FSEvent[A-Za-z]+\(|kFSEventStreamEventIdSinceNow|kFSEventStreamEventExtended' "$fse"
  echo "== FSEvents.h, the comments the recovery rules rely on"
  python3 - "$fse" <<'PY'
import re, sys
text = open(sys.argv[1], encoding="utf-8", errors="replace").read()
for name in ("kFSEventStreamEventFlagMustScanSubDirs", "kFSEventStreamEventFlagUserDropped", "kFSEventStreamEventFlagEventIdsWrapped",
             "kFSEventStreamEventFlagHistoryDone", "kFSEventStreamEventFlagRootChanged", "FSEventStreamGetLatestEventId", "FSEventsGetCurrentEventId",
             "FSEventsCopyUUIDForDevice", "FSEventsGetLastEventIdForDeviceBeforeTime", "FSEventStreamFlushAsync", "FSEventStreamFlushSync"):
    at = re.search(r"^[^*\n]*\b" + name + r"\b\s*(=|\()", text, re.M)
    start = text.rfind("/*", 0, at.start()) if at else -1
    words = " ".join(re.sub(r"[*/]+", " ", text[start:text.find("*/", start)]).split()) if start >= 0 else "NOT FOUND"
    print(f"{name}: {words}")
PY
  echo "== man pages"
  for page in getattrlistbulk getattrlist renameatx_np setxattr flock fsgetpath; do
    path=$(man -w 2 "$page" 2>/dev/null || true)
    echo "$page(2): ${path:+present}"
  done
fi
