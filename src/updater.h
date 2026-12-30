#pragma once
#include <Arduino.h>
// Firmware from the project's GitHub releases: find out what the newest is,
// and fetch and install it on request. The install runs on the main loop,
// which it holds for the download; the screen shows the progress. A radio with
// a screen also asks by itself, a minute after it is online and then once a
// day, so the screen can offer what is new; it never installs unasked.
namespace updater {
  bool   latest(String& version, String& error);   // asks the release page; false with a reason
  bool   newer(const String& version);              // than the running firmware
  void   install();                                 // on the next loop: download, write, restart
  bool   installing();
  const String& offered();                          // a newer version the screen may offer, or ""; main loop only
  void   later();                                   // not now: no offer until the next daily look
  bool   failed();                                  // the last install did not work
  void   loop();
}
