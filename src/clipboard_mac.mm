#import <AppKit/AppKit.h>

#include "clipboard_mac.h"

#include <chrono>
#include <cstring>
#include <thread>

namespace {
/**
 * 读取原剪贴板所有可用格式，供取词完成后恢复。
 * @param pasteboard 当前系统剪贴板。
 * @returns 与原剪贴板项目相互独立的副本。
 */
NSArray<NSPasteboardItem *> *SnapshotPasteboard(NSPasteboard *pasteboard) {
  NSMutableArray<NSPasteboardItem *> *snapshot = [NSMutableArray array];
  for (NSPasteboardItem *item in pasteboard.pasteboardItems) {
    auto *copy = [[[NSPasteboardItem alloc] init] autorelease];
    for (NSPasteboardType type in item.types) {
      if (NSData *data = [item dataForType:type]) {
        [copy setData:data forType:type];
      }
    }
    if (copy.types.count > 0) [snapshot addObject:copy];
  }
  return snapshot;
}

/**
 * 读取剪贴板里已完成写入的选区。
 * @param pasteboard 本次取词使用的剪贴板。
 * @param capture 存放文本、文件和图像的结果。
 * @returns 至少取得一种可用格式时为 true。
 */
bool ReadCapturedPasteboard(NSPasteboard *pasteboard, MacClipboardCapture &capture) {
  NSString *text = [pasteboard stringForType:NSPasteboardTypeString];
  if (text.length > 0) {
    NSData *utf8 = [text dataUsingEncoding:NSUTF8StringEncoding];
    capture.text.assign(static_cast<const char *>(utf8.bytes), utf8.length);
  }

  if ([pasteboard.types containsObject:NSPasteboardTypeFileURL]) {
    NSArray<NSURL *> *urls = [pasteboard readObjectsForClasses:@[ NSURL.class ]
                                                      options:@{ NSPasteboardURLReadingFileURLsOnlyKey : @YES }];
    for (NSURL *url in urls) {
      if (url.fileURL && url.path.length > 0) capture.files.emplace_back(url.path.UTF8String);
    }
  }

  NSData *png = [pasteboard dataForType:NSPasteboardTypePNG];
  if (png.length == 0) {
    NSData *tiff = [pasteboard dataForType:NSPasteboardTypeTIFF];
    if (tiff.length > 0) {
      NSBitmapImageRep *bitmap = [NSBitmapImageRep imageRepWithData:tiff];
      png = [bitmap representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
    }
  }
  if (png.length > 0) capture.image = [png base64EncodedStringWithOptions:0].UTF8String;

  return !capture.text.empty() || !capture.files.empty() || !capture.image.empty();
}
}  // namespace

/**
 * 模拟复制并等待新的剪贴板数据，供同步入口和后台工作线程共用。
 * @param keyboardTap 模拟按键函数，非零表示已发送。
 * @returns 本次捕获的内容和诊断状态。
 */
MacClipboardCapture CaptureSelectedContentMac(int (*keyboardTap)(const char *, const char *)) {
  @autoreleasepool {
    MacClipboardCapture result;
    NSPasteboard *pasteboard = NSPasteboard.generalPasteboard;
    if (@available(macOS 15.4, *)) {
      if (pasteboard.accessBehavior == NSPasteboardAccessBehaviorAlwaysDeny) {
        result.status = "pasteboard-access-denied";
        return result;
      }
    }
    const NSInteger previousCount = pasteboard.changeCount;
    NSArray<NSPasteboardItem *> *snapshot = SnapshotPasteboard(pasteboard);
    if (pasteboard.changeCount != previousCount) {
      result.status = "pasteboard-changed-before-copy";
      return result;
    }

    // 继续通过系统按键事件，由当前前台应用处理复制。
    if (!keyboardTap("c", "meta")) {
      result.status = "copy-event-not-posted";
      return result;
    }

    using namespace std::chrono_literals;
    const auto deadline = std::chrono::steady_clock::now() + 250ms;
    NSInteger observedCount = previousCount;
    do {
      observedCount = pasteboard.changeCount;
      if (observedCount != previousCount) {
        MacClipboardCapture captured;
        // 计数先变化、具体数据稍后写入时，继续等待可读取的内容。
        if (ReadCapturedPasteboard(pasteboard, captured) && pasteboard.changeCount == observedCount) {
          [pasteboard clearContents];
          if (snapshot.count > 0) [pasteboard writeObjects:snapshot];
          captured.status = "captured";
          return captured;
        }
      }
      std::this_thread::sleep_for(10ms);
    } while (std::chrono::steady_clock::now() < deadline);
    // 未读到有效内容时不恢复旧内容，避免打断源应用写入。
    result.changeCountBefore = previousCount;
    result.changeCountAfter = observedCount;
    result.status = observedCount == previousCount ? "pasteboard-unchanged" : "pasteboard-no-data";
    return result;
  }
}

/**
 * 在 JS 线程生成插件原有的取词结果结构。
 * @param env Node-API 环境。
 * @param capture 原生取词结果。
 * @param diagnostics 可选的诊断对象，不包含剪贴板内容。
 * @returns 捕获到的文本、文件和 PNG 图像。
 */
Napi::Array EncodeSelectedContentMac(Napi::Env env,
                                     const MacClipboardCapture &capture,
                                     Napi::Object diagnostics) {
  if (!diagnostics.IsEmpty()) {
    diagnostics.Set("status", capture.status);
    if (strcmp(capture.status, "pasteboard-unchanged") == 0 ||
        strcmp(capture.status, "pasteboard-no-data") == 0) {
      diagnostics.Set("changeCountBefore", static_cast<double>(capture.changeCountBefore));
      diagnostics.Set("changeCountAfter", static_cast<double>(capture.changeCountAfter));
    }
  }

  Napi::Array result = Napi::Array::New(env);
  uint32_t index = 0;
  if (!capture.text.empty()) {
    auto item = Napi::Object::New(env);
    item.Set("type", "text");
    item.Set("data", capture.text);
    result.Set(index++, item);
  }

  if (!capture.files.empty()) {
    auto files = Napi::Array::New(env);
    for (uint32_t i = 0; i < capture.files.size(); ++i) files.Set(i, capture.files[i]);
    auto item = Napi::Object::New(env);
    item.Set("type", "file");
    item.Set("data", files);
    result.Set(index++, item);
  }

  if (!capture.image.empty()) {
    auto item = Napi::Object::New(env);
    item.Set("type", "image");
    item.Set("data", capture.image);
    item.Set("format", "png");
    item.Set("encoding", "base64");
    result.Set(index++, item);
  }

  return result;
}
