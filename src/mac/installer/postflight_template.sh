#!/bin/sh
CONSOLE_USER=`/usr/bin/stat -f%Su /dev/console`
/usr/bin/sudo -u $CONSOLE_USER /usr/bin/killall MozcConverter > /dev/null
/usr/bin/sudo -u $CONSOLE_USER /usr/bin/killall MozcRenderer > /dev/null
/usr/bin/sudo -u $CONSOLE_USER /usr/bin/killall Mozc > /dev/null

# Re-register the per-user LaunchAgents so launchd picks up the new code
# signature (cdhash) of the just-installed binaries. Without this, an in-place
# upgrade of the ad-hoc-signed bundle keeps the previous cdhash registered and
# macOS (codeSigningMonitor, macOS 14+) kills the relaunched MozcConverter with
# a "Launch Constraint Violation", breaking conversion until logout/reboot.
CONSOLE_UID=`/usr/bin/id -u "$CONSOLE_USER" 2>/dev/null`
if [ -n "$CONSOLE_UID" ] && [ "$CONSOLE_USER" != "root" ]; then
  for LABEL in \
      org.mozc.inputmethod.Japanese.Converter \
      org.mozc.inputmethod.Japanese.Renderer; do
    PLIST="/Library/LaunchAgents/$LABEL.plist"
    /bin/launchctl asuser "$CONSOLE_UID" /bin/launchctl bootout "gui/$CONSOLE_UID/$LABEL" > /dev/null 2>&1
    if [ -f "$PLIST" ]; then
      /bin/launchctl asuser "$CONSOLE_UID" /bin/launchctl bootstrap "gui/$CONSOLE_UID" "$PLIST" > /dev/null 2>&1
    fi
  done
fi

/usr/bin/true
