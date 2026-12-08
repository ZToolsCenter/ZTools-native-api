#pragma once

#include <napi.h>
#include <string>
#include <vector>

struct MacClipboardCapture {
  const char *status = "pasteboard-unchanged";
  std::string text;
  std::vector<std::string> files;
  std::string image;
  long changeCountBefore = 0;
  long changeCountAfter = 0;
};

MacClipboardCapture CaptureSelectedContentMac(
    int (*keyboardTap)(const char *, const char *));
Napi::Array EncodeSelectedContentMac(Napi::Env env,
                                     const MacClipboardCapture &capture,
                                     Napi::Object diagnostics);
