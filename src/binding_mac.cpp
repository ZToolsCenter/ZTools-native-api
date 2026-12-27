#include <CoreGraphics/CoreGraphics.h>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <napi.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <string>
#include <vector>
#include <atomic>
#include <unistd.h>  // For usleep

#include "clipboard_mac.h"
#include "provider_bridge.h"
#include "logger_binding.h"

// Swift 动态库函数类型定义
typedef void (*ClipboardCallback)();          // 无参数回调
typedef void (*WindowCallback)(const char *); // 带JSON字符串参数回调
typedef void (*StartMonitorFunc)(ClipboardCallback);
typedef void (*StopMonitorFunc)();
typedef void (*SetClipboardPollingBoostFunc)(int32_t, int32_t);
typedef void (*StartWindowMonitorFunc)(WindowCallback);
typedef void (*StopWindowMonitorFunc)();
typedef char *(*GetActiveWindowFunc)();
typedef int (*ActivateWindowFunc)(const char *);
typedef int (*SimulatePasteFunc)(); // 模拟粘贴功能
typedef int (*SimulateKeyboardTapFunc)(const char *,
                                       const char *); // 模拟键盘按键功能
typedef int (*UnicodeTypeFunc)(const char *);              // Unicode 字符输入
typedef int (*SetClipboardFilesFunc)(const char *);        // 设置剪贴板文件
typedef void (*MouseEventCB)(const char *);                       // 鼠标事件回调
typedef void (*StartMouseMonitorFunc)(const char *, int, MouseEventCB); // 启动鼠标监控
typedef void (*StopMouseMonitorFunc)();                            // 停止鼠标监控
typedef void (*ReplayMouseEventsFunc)();                           // 重放鼠标事件
typedef int (*SimulateMouseMoveFunc)(double, double);              // 模拟鼠标移动
typedef int (*SimulateMouseClickFunc)(double, double);             // 模拟鼠标单击
typedef int (*SimulateMouseDoubleClickFunc)(double, double);       // 模拟鼠标双击
typedef int (*SimulateMouseRightClickFunc)(double, double);        // 模拟鼠标右击
typedef void (*ColorPickerCB)(const char *);                       // 取色器回调
typedef void (*StartColorPickerFunc)(ColorPickerCB);               // 启动取色器
typedef void (*StopColorPickerFunc)();                             // 停止取色器
typedef void *(*FetchFileIconFunc)(const char *, size_t *);        // 获取文件图标 PNG
typedef char *(*GetAllFinderWindowsFunc)();                        // 获取所有 Finder 窗口
typedef int (*SetAddressBarFunc)(const char *, const char *);       // 设置 Finder/文件对话框地址
typedef char *(*QueryTrashFunc)();                                  // 查询废纸篓项目数（返回 JSON）
typedef char *(*EmptyTrashFunc)(int32_t);                           // 清倒废纸篓（返回 JSON）
typedef void (*ScreenshotResultCB)(const char *);                   // 截图会话结果回调（JSON 字符串）
typedef int (*PrimeScreenshotFrameFunc)();                          // 预抓整屏帧（返回 1/0）
typedef int (*StartRegionCaptureFunc)(const char *, ScreenshotResultCB); // 启动区域截图会话（返回 1 受理/0 拒绝）
typedef void (*AbortLongCaptureFunc)();                             // 中止长截图滚动捕获
typedef int32_t (*ProviderInvokeAsyncCB)(uint64_t, const char *, const char *,
                                         char **); // Swift 侧 provider 异步调用（invokeAsync 包装）
typedef void (*ProviderCancelCB)(uint64_t);        // Swift 侧 provider 请求取消包装
typedef int32_t (*ProviderReadyCB)(void);          // Swift 侧 provider 桥就绪查询
typedef int32_t (*RegisterNativeBridgeFunc)(ProviderInvokeAsyncCB, ProviderCancelCB,
                                            ProviderReadyCB); // 注册原生桥函数指针（进程级一次）
typedef void (*ProviderResultForSwiftFn)(uint64_t, int32_t, const char *,
                                         const char *); // Swift 侧结果接收（bridge 异步回投目标）

// 全局变量
static void *swiftLibHandle = nullptr;
static napi_threadsafe_function tsfn = nullptr;
static napi_threadsafe_function windowTsfn = nullptr;
static StartMonitorFunc startMonitorFunc = nullptr;
static StopMonitorFunc stopMonitorFunc = nullptr;
static SetClipboardPollingBoostFunc setClipboardPollingBoostFunc = nullptr;
static StartWindowMonitorFunc startWindowMonitorFunc = nullptr;
static StopWindowMonitorFunc stopWindowMonitorFunc = nullptr;
static GetActiveWindowFunc getActiveWindowFunc = nullptr;
static ActivateWindowFunc activateWindowFunc = nullptr;
static SimulatePasteFunc simulatePasteFunc = nullptr; // 模拟粘贴函数
static SimulateKeyboardTapFunc simulateKeyboardTapFunc =
    nullptr; // 模拟键盘按键函数
static UnicodeTypeFunc unicodeTypeFunc = nullptr; // Unicode 字符输入函数
static SetClipboardFilesFunc setClipboardFilesFunc = nullptr; // 设置剪贴板文件函数
static napi_threadsafe_function mouseTsfn = nullptr;
static StartMouseMonitorFunc startMouseMonitorFunc = nullptr;
static StopMouseMonitorFunc stopMouseMonitorFunc = nullptr;
static ReplayMouseEventsFunc replayMouseEventsFunc = nullptr;
static SimulateMouseMoveFunc simulateMouseMoveFunc = nullptr;
static SimulateMouseClickFunc simulateMouseClickFunc = nullptr;
static SimulateMouseDoubleClickFunc simulateMouseDoubleClickFunc = nullptr;
static SimulateMouseRightClickFunc simulateMouseRightClickFunc = nullptr;
static napi_threadsafe_function colorPickerTsfn = nullptr;
static StartColorPickerFunc startColorPickerFunc = nullptr;
static StopColorPickerFunc stopColorPickerFunc = nullptr;
static FetchFileIconFunc fetchFileIconFunc = nullptr;
static GetAllFinderWindowsFunc getAllFinderWindowsFunc = nullptr;
static SetAddressBarFunc setAddressBarFunc = nullptr;
static QueryTrashFunc queryTrashFunc = nullptr;
static EmptyTrashFunc emptyTrashFunc = nullptr;
static std::atomic<bool> g_isPaused{false}; // 剪贴板监控暂停状态

static std::atomic<bool> g_selectionCaptureInProgress{false};

// 截图模块（Swift 实现，见 src/screenshot/macos/ScreenshotMac.swift）
static napi_threadsafe_function screenshotTsfn = nullptr;   // 截图结果回调线程安全函数
static PrimeScreenshotFrameFunc primeScreenshotFrameFunc = nullptr;
static StartRegionCaptureFunc startRegionCaptureFunc = nullptr;
static AbortLongCaptureFunc abortLongCaptureFunc = nullptr;
// 截图会话进行中标志（重入保护，对齐 Windows g_isCapturing）：start 受理前置 true，
// Swift 会话出口回调（OnScreenshotResult）或 Swift 拒绝受理时复位 false。
// JS 线程串行读写，Swift 侧仅通过回调间接复位，无需更强同步。
static std::atomic<bool> g_screenshotInProgress(false);

// ==================== 原生桥 C 包装（供 Swift dylib 经函数指针调用） ====================
// 背景：Provider 桥（provider_bridge.h）的 TSFN/登记表存活于本 .node 模块内，
// Swift dylib 无法直接链接；库加载时经 ztoolsRegisterNativeBridge 把下列包装的
// 函数指针注入 Swift 侧（进程级一次）。macOS 截图翻译走异步通路（InvokeAsync +
// requestId + 结果回调），Swift 发起后立即返回，不阻塞等待 JS——截图会话为
// 非阻塞生命周期对象，N-API 调用栈立即返回，宿主进程（Electron 主进程等）的
// 事件循环照常运转 Node/libuv/V8 与 AppKit，TSFN 派发与 provider 网络请求由
// 宿主自身驱动，无需截图模块补驱动。
// 约定：errorOut 为 malloc 分配的 C 字符串，调用方（Swift）用毕 free。

// provider 桥就绪查询（转发 ztools_provider_bridge::IsReady）。
extern "C" int32_t ZtoolsProviderIsReadyForSwift() {
  return ztools_provider_bridge::IsReady() ? 1 : 0;
}

// Swift 侧结果接收函数（dlsym 自 dylib 的 ztoolsSwiftProviderResultHandler，
// LoadSwiftLibrary 时解析；库加载后恒有效）。回投线程 = 触发来源线程（JS 线程），
// Swift 实现只做线程安全入队。
static ProviderResultForSwiftFn providerResultForSwift = nullptr;

// 桥异步回调适配：把 InvokeAsync 的结果转投给 Swift 侧结果接收函数。
static void ProviderResultTrampoline(uint64_t requestId, bool ok, const char *valueJson,
                                     const char *error, void * /*userData*/) {
  if (providerResultForSwift != nullptr) {
    providerResultForSwift(requestId, ok ? 1 : 0, valueJson, error);
  }
}

// provider 桥异步调用（转发 ztools_provider_bridge::InvokeAsync）：非阻塞，
// 可在包括 JS 主线程在内的任意线程调用；受理后结果经
// ztoolsSwiftProviderResultHandler 异步回投 Swift，恰好一次（拒绝时不回投）。
// 超时由 Swift 侧驱动（deadline 扫描 + ZtoolsProviderCancelRequestForSwift）。
// 返回 1 已受理 / 0 拒绝（*errorOut 置为可读错误）。
extern "C" int32_t ZtoolsProviderInvokeAsyncForSwift(uint64_t requestId, const char *type,
                                                     const char *inputJson, char **errorOut) {
  if (errorOut != nullptr) *errorOut = nullptr;
  if (providerResultForSwift == nullptr) {
    if (errorOut != nullptr) *errorOut = strdup("provider result handler not registered");
    return 0;
  }
  ztools_provider_bridge::InvokeAccept accept = ztools_provider_bridge::InvokeAsync(
      requestId, type != nullptr ? type : "", inputJson != nullptr ? inputJson : "",
      ProviderResultTrampoline, nullptr);
  if (!accept.accepted) {
    if (errorOut != nullptr) *errorOut = strdup(accept.error.c_str());
    return 0;
  }
  return 1;
}

// 取消一个进行中的异步 provider 请求（转发 ztools_provider_bridge::CancelAsync）：
// 登记立即移除，JS 晚到的回传被桥静默丢弃（不触发 Swift 回调）；幂等。
extern "C" void ZtoolsProviderCancelRequestForSwift(uint64_t requestId) {
  ztools_provider_bridge::CancelAsync(requestId);
}

// 在主线程调用 JS 回调
void CallJs(napi_env env, napi_value js_callback, void *context, void *data) {
  if (env != nullptr && js_callback != nullptr) {
    // 不传递任何参数，只调用回调
    napi_value global;
    napi_get_global(env, &global);
    napi_call_function(env, global, js_callback, 0, nullptr, nullptr);
  }
}

// Swift 回调 -> 推送到线程安全队列
void OnClipboardChanged() {
  if (tsfn != nullptr && !g_isPaused && !g_selectionCaptureInProgress) {
    ZLOG_DEBUG("clipboard", "changed -> notify JS");
    // 不需要传递数据
    napi_call_threadsafe_function(tsfn, nullptr, napi_tsfn_nonblocking);
  }
}

// 辅助函数：从JSON字符串中解析数字值
int parseJsonNumber(const std::string &jsonString, const std::string &key) {
  std::string searchKey = "\"" + key + "\":";
  size_t pos = jsonString.find(searchKey);
  if (pos != std::string::npos) {
    size_t start = pos + searchKey.length();
    size_t end = start;
    // 查找数字的结束位置（遇到逗号、大括号或引号）
    while (end < jsonString.length() && jsonString[end] != ',' &&
           jsonString[end] != '}' && jsonString[end] != '"') {
      end++;
    }
    if (end > start) {
      try {
        return std::stoi(jsonString.substr(start, end - start));
      } catch (...) {
        return 0;
      }
    }
  }
  return 0;
}

Napi::Value ParseJsonValue(Napi::Env env, const std::string &jsonString) {
  Napi::Object json = env.Global().Get("JSON").As<Napi::Object>();
  Napi::Function parse = json.Get("parse").As<Napi::Function>();
  return parse.Call(json, {Napi::String::New(env, jsonString)});
}

// 在主线程调用 JS 回调（窗口监控，带JSON参数）
void CallWindowJs(napi_env env, napi_value js_callback, void *context,
                  void *data) {
  if (env != nullptr && js_callback != nullptr && data != nullptr) {
    char *jsonStr = static_cast<char *>(data);
    Napi::Env napiEnv(env);
    std::string jsonString(jsonStr);
    free(jsonStr);

    napi_value global;
    napi_get_global(env, &global);
    Napi::Value parsed = ParseJsonValue(napiEnv, jsonString);
    napi_value resultValue = parsed;
    napi_call_function(env, global, js_callback, 1, &resultValue, nullptr);
  }
}

// Swift 窗口回调 -> 推送到线程安全队列
void OnWindowChanged(const char *jsonStr) {
  if (windowTsfn != nullptr && jsonStr != nullptr) {
    ZLOG_DEBUG("window", "changed -> notify JS");
    // 复制字符串
    char *jsonCopy = strdup(jsonStr);
    napi_call_threadsafe_function(windowTsfn, jsonCopy, napi_tsfn_nonblocking);
  }
}

// 获取当前 .node 文件所在目录
std::string GetModuleDirectory() {
  Dl_info info;
  // 获取当前函数的地址，从而定位到 .node 文件
  if (dladdr((void *)GetModuleDirectory, &info) && info.dli_fname) {
    std::string path(info.dli_fname);
    size_t lastSlash = path.find_last_of('/');
    if (lastSlash != std::string::npos) {
      return path.substr(0, lastSlash);
    }
  }
  return ".";
}

// 加载 Swift 动态库
bool LoadSwiftLibrary(Napi::Env env) {
  if (swiftLibHandle != nullptr) {
    return true; // 已加载
  }

  std::string moduleDir = GetModuleDirectory();

  // 尝试多个路径（优先级从高到低）
  std::vector<std::string> paths = {// 1. .node 文件同目录（最常见的部署方式）
                                    moduleDir + "/libZToolsNative.dylib",
                                    // 2. .node 文件的上级 lib 目录
                                    moduleDir + "/../lib/libZToolsNative.dylib",
                                    // 3. 当前工作目录的 lib 子目录（开发环境）
                                    "./lib/libZToolsNative.dylib",
                                    // 4. 当前工作目录（开发环境备选）
                                    "./libZToolsNative.dylib",
                                    // 5. 相对路径备选
                                    "../lib/libZToolsNative.dylib"};

  std::string lastError;
  for (const auto &path : paths) {
    swiftLibHandle = dlopen(path.c_str(), RTLD_NOW);
    if (swiftLibHandle != nullptr) {
      ZLOG_INFO("core", "swift library loaded: %s", path.c_str());
      break;
    }
    lastError = dlerror();
  }

  if (swiftLibHandle == nullptr) {
    std::string errorMsg = "Failed to load Swift library.\n";
    errorMsg += "Module directory: " + moduleDir + "\n";
    errorMsg += "Tried paths:\n";
    for (const auto &path : paths) {
      errorMsg += "  - " + path + "\n";
    }
    errorMsg += "Last error: " + lastError;

    ZLOG_ERROR("core", "%s", errorMsg.c_str());
    Napi::Error::New(env, errorMsg).ThrowAsJavaScriptException();
    return false;
  }

  // 加载函数符号
  startMonitorFunc =
      (StartMonitorFunc)dlsym(swiftLibHandle, "startClipboardMonitor");
  stopMonitorFunc =
      (StopMonitorFunc)dlsym(swiftLibHandle, "stopClipboardMonitor");
  setClipboardPollingBoostFunc =
      (SetClipboardPollingBoostFunc)dlsym(swiftLibHandle, "setClipboardPollingBoost");
  startWindowMonitorFunc =
      (StartWindowMonitorFunc)dlsym(swiftLibHandle, "startWindowMonitor");
  stopWindowMonitorFunc =
      (StopWindowMonitorFunc)dlsym(swiftLibHandle, "stopWindowMonitor");
  getActiveWindowFunc =
      (GetActiveWindowFunc)dlsym(swiftLibHandle, "getActiveWindow");
  activateWindowFunc =
      (ActivateWindowFunc)dlsym(swiftLibHandle, "activateWindow");
  simulatePasteFunc = (SimulatePasteFunc)dlsym(swiftLibHandle, "simulatePaste");
  simulateKeyboardTapFunc =
      (SimulateKeyboardTapFunc)dlsym(swiftLibHandle, "simulateKeyboardTap");
  unicodeTypeFunc =
      (UnicodeTypeFunc)dlsym(swiftLibHandle, "unicodeType");
  setClipboardFilesFunc =
      (SetClipboardFilesFunc)dlsym(swiftLibHandle, "setClipboardFiles");
  startMouseMonitorFunc =
      (StartMouseMonitorFunc)dlsym(swiftLibHandle, "startMouseMonitor");
  stopMouseMonitorFunc =
      (StopMouseMonitorFunc)dlsym(swiftLibHandle, "stopMouseMonitor");
  replayMouseEventsFunc =
      (ReplayMouseEventsFunc)dlsym(swiftLibHandle, "replayMouseEvents");
  simulateMouseMoveFunc =
      (SimulateMouseMoveFunc)dlsym(swiftLibHandle, "simulateMouseMove");
  simulateMouseClickFunc =
      (SimulateMouseClickFunc)dlsym(swiftLibHandle, "simulateMouseClick");
  simulateMouseDoubleClickFunc =
      (SimulateMouseDoubleClickFunc)dlsym(swiftLibHandle, "simulateMouseDoubleClick");
  simulateMouseRightClickFunc =
      (SimulateMouseRightClickFunc)dlsym(swiftLibHandle, "simulateMouseRightClick");
  startColorPickerFunc =
      (StartColorPickerFunc)dlsym(swiftLibHandle, "startColorPicker");
  stopColorPickerFunc =
      (StopColorPickerFunc)dlsym(swiftLibHandle, "stopColorPicker");
  fetchFileIconFunc = (FetchFileIconFunc)dlsym(swiftLibHandle, "fetchFileIcon");
  getAllFinderWindowsFunc =
      (GetAllFinderWindowsFunc)dlsym(swiftLibHandle, "getAllFinderWindows");
  setAddressBarFunc =
      (SetAddressBarFunc)dlsym(swiftLibHandle, "setAddressBar");
  queryTrashFunc =
      (QueryTrashFunc)dlsym(swiftLibHandle, "queryTrash");
  emptyTrashFunc =
      (EmptyTrashFunc)dlsym(swiftLibHandle, "emptyTrash");
  primeScreenshotFrameFunc =
      (PrimeScreenshotFrameFunc)dlsym(swiftLibHandle, "primeScreenshotFrame");
  startRegionCaptureFunc =
      (StartRegionCaptureFunc)dlsym(swiftLibHandle, "startRegionCaptureWithPrimedFrame");
  abortLongCaptureFunc =
      (AbortLongCaptureFunc)dlsym(swiftLibHandle, "abortLongCapture");
  // 原生桥注册（截图翻译用：provider 异步调用 / 请求取消 / 就绪查询三个包装的
  // 函数指针注入 Swift；结果回投方向经 dlsym 解析 Swift 侧导出）。
  // 注册失败不阻断库加载（旧 dylib 无该导出时仅翻译功能降级），日志记录。
  providerResultForSwift =
      (ProviderResultForSwiftFn)dlsym(swiftLibHandle, "ztoolsSwiftProviderResultHandler");
  if (providerResultForSwift == nullptr) {
    ZLOG_WARN("core", "ztoolsSwiftProviderResultHandler not found (translate disabled)");
  }
  RegisterNativeBridgeFunc registerNativeBridge =
      (RegisterNativeBridgeFunc)dlsym(swiftLibHandle, "ztoolsRegisterNativeBridge");
  if (registerNativeBridge != nullptr) {
    int32_t registered = registerNativeBridge(ZtoolsProviderInvokeAsyncForSwift,
                                              ZtoolsProviderCancelRequestForSwift,
                                              ZtoolsProviderIsReadyForSwift);
    ZLOG_INFO("core", "native bridge registered for swift dylib -> %d", registered);
  } else {
    ZLOG_WARN("core", "ztoolsRegisterNativeBridge not found (translate disabled)");
  }

  if (!startMonitorFunc || !stopMonitorFunc || !startWindowMonitorFunc ||
      !stopWindowMonitorFunc || !getActiveWindowFunc || !activateWindowFunc ||
      !simulatePasteFunc || !simulateKeyboardTapFunc || !unicodeTypeFunc ||
      !simulateMouseMoveFunc || !simulateMouseClickFunc ||
      !simulateMouseDoubleClickFunc || !simulateMouseRightClickFunc ||
      !startMouseMonitorFunc || !stopMouseMonitorFunc ||
      !startColorPickerFunc || !stopColorPickerFunc ||
      !setClipboardFilesFunc || !fetchFileIconFunc ||
      !primeScreenshotFrameFunc || !startRegionCaptureFunc ||
      !abortLongCaptureFunc) {
    ZLOG_ERROR("core", "failed to load Swift function symbols");
    Napi::Error::New(env, "Failed to load Swift functions")
        .ThrowAsJavaScriptException();
    dlclose(swiftLibHandle);
    swiftLibHandle = nullptr;
    return false;
  }

  return true;
}

// 启动监控
Napi::Value StartMonitor(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (!LoadSwiftLibrary(env)) {
    return env.Undefined();
  }

  if (info.Length() < 1 || !info[0].IsFunction()) {
    Napi::TypeError::New(env, "Expected a callback function")
        .ThrowAsJavaScriptException();
    return env.Undefined();
  }

  if (tsfn != nullptr) {
    Napi::Error::New(env, "Monitor already started")
        .ThrowAsJavaScriptException();
    return env.Undefined();
  }

  // 创建线程安全函数
  napi_value callback = info[0];
  napi_value resource_name;
  napi_create_string_utf8(env, "ClipboardCallback", NAPI_AUTO_LENGTH,
                          &resource_name);

  napi_create_threadsafe_function(env, callback, nullptr, resource_name, 0, 1,
                                  nullptr, nullptr, nullptr, CallJs, &tsfn);

  // 启动 Swift 监控
  startMonitorFunc(OnClipboardChanged);
  ZLOG_INFO("clipboard", "monitor started (swift)");

  return env.Undefined();
}

// 停止监控
Napi::Value StopMonitor(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (stopMonitorFunc != nullptr) {
    stopMonitorFunc();
  }

  if (tsfn != nullptr) {
    napi_release_threadsafe_function(tsfn, napi_tsfn_release);
    tsfn = nullptr;
  }

  g_isPaused = false; // 重置暂停状态
  ZLOG_INFO("clipboard", "monitor stopped");

  return env.Undefined();
}

// 暂停剪贴板监控
Napi::Value PauseMonitor(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();
  g_isPaused = true;
  ZLOG_DEBUG("clipboard", "paused");
  return env.Undefined();
}

// 恢复剪贴板监控
Napi::Value ResumeMonitor(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();
  g_isPaused = false;
  ZLOG_DEBUG("clipboard", "resumed");
  return env.Undefined();
}

// 设置剪贴板轮询加速
Napi::Value SetClipboardPollingBoost(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (info.Length() < 2 || !info[0].IsNumber() || !info[1].IsNumber()) {
    Napi::TypeError::New(env, "Expected intervalMs and durationMs numbers")
        .ThrowAsJavaScriptException();
    return env.Undefined();
  }

  if (setClipboardPollingBoostFunc == nullptr) {
    Napi::Error::New(env, "setClipboardPollingBoost is not available")
        .ThrowAsJavaScriptException();
    return env.Undefined();
  }

  const int32_t intervalMs = info[0].As<Napi::Number>().Int32Value();
  const int32_t durationMs = info[1].As<Napi::Number>().Int32Value();
  setClipboardPollingBoostFunc(intervalMs, durationMs);
  return env.Undefined();
}

/**
 * 执行已取得独占权的剪贴板采集，并给监控留出处理恢复通知的时间。
 * @param monitorActive 调用时剪贴板监控是否启用。
 * @returns 原生取词结果。
 */
MacClipboardCapture CaptureAndReleaseClipboard(bool monitorActive) {
  auto capture = CaptureSelectedContentMac(simulateKeyboardTapFunc);
  if (monitorActive) usleep(50000);
  g_selectionCaptureInProgress = false;
  return capture;
}

/**
 * 通过同步接口读取当前选区，供现有原生调用方使用。
 * @param info Node-API 调用上下文。
 * @returns 捕获到的文本、文件和图像。
 * @throws Swift 动态库无法加载时报告原生错误。
 */
Napi::Value GetSelectedContent(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();
  if (!LoadSwiftLibrary(env)) return Napi::Array::New(env);

  Napi::Object diagnostics = info[0].IsObject() ? info[0].As<Napi::Object>() : Napi::Object();
  // 快捷键后台取词期间，兼容入口也不能发起第二次复制。
  if (g_selectionCaptureInProgress.exchange(true)) {
    MacClipboardCapture busy;
    busy.status = "capture-in-progress";
    return EncodeSelectedContentMac(env, busy, diagnostics);
  }
  return EncodeSelectedContentMac(env, CaptureAndReleaseClipboard(tsfn != nullptr && !g_isPaused),
                                   diagnostics);
}

class SelectedContentWorker : public Napi::AsyncWorker {
public:
  /**
   * 保存一次异步采集的返回对象和监控状态。
   * @param env Node-API 环境。
   * @param diagnostics JS 线程用于接收诊断的对象。
   * @param monitorActive 开始时剪贴板监控是否启用。
   * @returns 本次采集任务。
   */
  SelectedContentWorker(Napi::Env env, Napi::Object diagnostics, bool monitorActive)
      : Napi::AsyncWorker(env), deferred_(Napi::Promise::Deferred::New(env)),
        diagnostics_(Napi::Persistent(diagnostics)), monitorActive_(monitorActive) {}

  /**
   * 获取异步结果供主进程等待。
   * @returns 采集结束时交付选区的 Promise。
   */
  Napi::Promise Promise() const { return deferred_.Promise(); }

protected:
  /**
   * 在后台线程模拟复制并等待剪贴板，保持 Electron 主线程继续处理系统事件。
   * @returns 无返回值。
   */
  void Execute() override {
    capture_ = CaptureAndReleaseClipboard(monitorActive_);
  }

  /**
   * 回到 JS 线程交付结果。
   * @returns 无返回值。
   */
  void OnOK() override {
    deferred_.Resolve(EncodeSelectedContentMac(Env(), capture_, diagnostics_.Value()));
  }

private:
  Napi::Promise::Deferred deferred_;
  Napi::ObjectReference diagnostics_;
  bool monitorActive_;
  MacClipboardCapture capture_;
};

/**
 * 启动异步剪贴板取词，避免主线程阻塞模拟按键的投递。
 * @param info Node-API 调用上下文。
 * @returns 捕获完成后解析为选区内容的 Promise。
 * @throws Swift 动态库无法加载时报告原生错误。
 */
Napi::Value GetSelectedContentAsync(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();
  if (!LoadSwiftLibrary(env)) return env.Undefined();

  Napi::Object diagnostics = info[0].IsObject() ? info[0].As<Napi::Object>() : Napi::Object::New(env);
  if (g_selectionCaptureInProgress.exchange(true)) {
    MacClipboardCapture busy;
    busy.status = "capture-in-progress";
    auto deferred = Napi::Promise::Deferred::New(env);
    deferred.Resolve(EncodeSelectedContentMac(env, busy, diagnostics));
    return deferred.Promise();
  }

  // 只有成功加入工作队列的任务才持有剪贴板采集权。
  auto *worker = new SelectedContentWorker(env, diagnostics, tsfn != nullptr && !g_isPaused);
  auto promise = worker->Promise();
  worker->Queue();
  if (env.IsExceptionPending()) {
    g_selectionCaptureInProgress = false;
    delete worker;
    return env.Undefined();
  }
  return promise;
}

/**
 * 读取当前 macOS 会话的修饰键状态。
 * @param info Node-API 调用上下文。
 * @returns Command、Control、Option 或 Shift 有任意键按下时为 true。
 */
Napi::Value AreModifierKeysPressed(const Napi::CallbackInfo &info) {
  const auto flags = CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState);
  constexpr auto modifiers = kCGEventFlagMaskCommand | kCGEventFlagMaskControl |
                             kCGEventFlagMaskAlternate | kCGEventFlagMaskShift;
  return Napi::Boolean::New(info.Env(), (flags & modifiers) != 0);
}

// 获取当前激活窗口
Napi::Value GetActiveWindow(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (!LoadSwiftLibrary(env)) {
    return env.Null();
  }

  char *jsonStr = getActiveWindowFunc();
  if (jsonStr == nullptr) {
    ZLOG_DEBUG("window", "getActiveWindow -> null");
    return env.Null();
  }

  std::string jsonString(jsonStr);
  free(jsonStr);
  ZLOG_DEBUG("window", "getActiveWindow -> %s", jsonString.c_str());
  return ParseJsonValue(env, jsonString);
}

// 激活指定窗口
Napi::Value ActivateWindow(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (!LoadSwiftLibrary(env)) {
    return Napi::Boolean::New(env, false);
  }

  if (info.Length() < 1 || !info[0].IsString()) {
    Napi::TypeError::New(env, "Expected a bundleId string")
        .ThrowAsJavaScriptException();
    return Napi::Boolean::New(env, false);
  }

  std::string bundleId = info[0].As<Napi::String>().Utf8Value();
  int success = activateWindowFunc(bundleId.c_str());
  ZLOG_INFO("window", "activate \"%s\" -> %s", bundleId.c_str(),
            success == 1 ? "ok" : "failed");
  return Napi::Boolean::New(env, success == 1);
}

// 启动窗口监控
Napi::Value StartWindowMonitor(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (!LoadSwiftLibrary(env)) {
    return env.Undefined();
  }

  if (info.Length() < 1 || !info[0].IsFunction()) {
    Napi::TypeError::New(env, "Expected a callback function")
        .ThrowAsJavaScriptException();
    return env.Undefined();
  }

  if (windowTsfn != nullptr) {
    Napi::Error::New(env, "Window monitor already started")
        .ThrowAsJavaScriptException();
    return env.Undefined();
  }

  // 创建线程安全函数
  napi_value callback = info[0];
  napi_value resource_name;
  napi_create_string_utf8(env, "WindowCallback", NAPI_AUTO_LENGTH,
                          &resource_name);

  napi_create_threadsafe_function(env, callback, nullptr, resource_name, 0, 1,
                                  nullptr, nullptr, nullptr, CallWindowJs,
                                  &windowTsfn);

  // 启动 Swift 窗口监控
  startWindowMonitorFunc(OnWindowChanged);
  ZLOG_INFO("window", "monitor started (swift)");

  return env.Undefined();
}

// 停止窗口监控
Napi::Value StopWindowMonitor(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (stopWindowMonitorFunc != nullptr) {
    stopWindowMonitorFunc();
  }

  if (windowTsfn != nullptr) {
    napi_release_threadsafe_function(windowTsfn, napi_tsfn_release);
    windowTsfn = nullptr;
  }

  ZLOG_INFO("window", "monitor stopped");
  return env.Undefined();
}

// 模拟粘贴
Napi::Value SimulatePaste(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (!LoadSwiftLibrary(env)) {
    return Napi::Boolean::New(env, false);
  }

  int success = simulatePasteFunc();
  return Napi::Boolean::New(env, success == 1);
}

// 模拟键盘按键
Napi::Value SimulateKeyboardTap(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (!LoadSwiftLibrary(env)) {
    return Napi::Boolean::New(env, false);
  }

  // 参数1：key（必需）
  if (info.Length() < 1 || !info[0].IsString()) {
    Napi::TypeError::New(env, "Expected key as first argument (string)")
        .ThrowAsJavaScriptException();
    return Napi::Boolean::New(env, false);
  }

  std::string key = info[0].As<Napi::String>().Utf8Value();

  // 参数2+：modifiers（可选）
  std::string modifiers = "";
  if (info.Length() > 1) {
    // 收集所有修饰键参数
    std::vector<std::string> modifierList;
    for (size_t i = 1; i < info.Length(); i++) {
      if (info[i].IsString()) {
        modifierList.push_back(info[i].As<Napi::String>().Utf8Value());
      }
    }

    // 用逗号连接
    if (!modifierList.empty()) {
      for (size_t i = 0; i < modifierList.size(); i++) {
        if (i > 0)
          modifiers += ",";
        modifiers += modifierList[i];
      }
    }
  }

  const char *modifiersPtr = modifiers.empty() ? nullptr : modifiers.c_str();
  int success = simulateKeyboardTapFunc(key.c_str(), modifiersPtr);
  return Napi::Boolean::New(env, success == 1);
}

// 检查回调返回值中的 shouldBlock 并触发重放
void CheckMouseShouldBlock(napi_env env, napi_value value) {
  if (value == nullptr) return;

  napi_valuetype valueType;
  napi_typeof(env, value, &valueType);
  if (valueType != napi_object) return;

  napi_value shouldBlockVal;
  napi_status propStatus = napi_get_named_property(env, value, "shouldBlock", &shouldBlockVal);
  if (propStatus != napi_ok || shouldBlockVal == nullptr) return;

  napi_valuetype sbType;
  napi_typeof(env, shouldBlockVal, &sbType);
  if (sbType != napi_boolean) return;

  bool shouldBlock;
  napi_get_value_bool(env, shouldBlockVal, &shouldBlock);
  if (!shouldBlock && replayMouseEventsFunc != nullptr) {
    replayMouseEventsFunc();
  }
}

// Promise.then() 回调：异步回调 resolve 后检查 shouldBlock
napi_value OnMousePromiseResolved(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1];
  napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);

  if (argc > 0) {
    CheckMouseShouldBlock(env, argv[0]);
  }

  napi_value undefined;
  napi_get_undefined(env, &undefined);
  return undefined;
}

// 模拟鼠标移动
Napi::Value SimulateMouseMove(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (!LoadSwiftLibrary(env)) {
    return Napi::Boolean::New(env, false);
  }

  if (info.Length() < 2 || !info[0].IsNumber() || !info[1].IsNumber()) {
    Napi::TypeError::New(env, "Expected x and y as number arguments")
        .ThrowAsJavaScriptException();
    return Napi::Boolean::New(env, false);
  }

  double x = info[0].As<Napi::Number>().DoubleValue();
  double y = info[1].As<Napi::Number>().DoubleValue();
  int success = simulateMouseMoveFunc(x, y);
  return Napi::Boolean::New(env, success == 1);
}

// 模拟鼠标左键单击
Napi::Value SimulateMouseClick(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (!LoadSwiftLibrary(env)) {
    return Napi::Boolean::New(env, false);
  }

  if (info.Length() < 2 || !info[0].IsNumber() || !info[1].IsNumber()) {
    Napi::TypeError::New(env, "Expected x and y as number arguments")
        .ThrowAsJavaScriptException();
    return Napi::Boolean::New(env, false);
  }

  double x = info[0].As<Napi::Number>().DoubleValue();
  double y = info[1].As<Napi::Number>().DoubleValue();
  int success = simulateMouseClickFunc(x, y);
  return Napi::Boolean::New(env, success == 1);
}

// 模拟鼠标左键双击
Napi::Value SimulateMouseDoubleClick(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (!LoadSwiftLibrary(env)) {
    return Napi::Boolean::New(env, false);
  }

  if (info.Length() < 2 || !info[0].IsNumber() || !info[1].IsNumber()) {
    Napi::TypeError::New(env, "Expected x and y as number arguments")
        .ThrowAsJavaScriptException();
    return Napi::Boolean::New(env, false);
  }

  double x = info[0].As<Napi::Number>().DoubleValue();
  double y = info[1].As<Napi::Number>().DoubleValue();
  int success = simulateMouseDoubleClickFunc(x, y);
  return Napi::Boolean::New(env, success == 1);
}

// 模拟鼠标右键单击
Napi::Value SimulateMouseRightClick(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (!LoadSwiftLibrary(env)) {
    return Napi::Boolean::New(env, false);
  }

  if (info.Length() < 2 || !info[0].IsNumber() || !info[1].IsNumber()) {
    Napi::TypeError::New(env, "Expected x and y as number arguments")
        .ThrowAsJavaScriptException();
    return Napi::Boolean::New(env, false);
  }

  double x = info[0].As<Napi::Number>().DoubleValue();
  double y = info[1].As<Napi::Number>().DoubleValue();
  int success = simulateMouseRightClickFunc(x, y);
  return Napi::Boolean::New(env, success == 1);
}

// 在主线程调用 JS 回调（鼠标事件）
void CallMouseJs(napi_env env, napi_value js_callback, void *context,
                 void *data) {
  if (env != nullptr && js_callback != nullptr && data != nullptr) {
    char *eventType = static_cast<char *>(data);
    Napi::Env napiEnv(env);
    Napi::Object callbackArg = Napi::Object::New(napiEnv);
    callbackArg.Set("type", Napi::String::New(napiEnv, eventType));
    free(eventType);

    napi_value global;
    napi_get_global(env, &global);
    napi_value argValue = callbackArg;
    napi_value result;
    napi_status status = napi_call_function(env, global, js_callback, 1, &argValue, &result);

    // 检查回调返回值：如果返回 {shouldBlock: false}，则重放被拦截的事件
    if (status == napi_ok && result != nullptr) {
      napi_valuetype resultType;
      napi_typeof(env, result, &resultType);

      if (resultType == napi_object) {
        // 检查是否为 Promise/thenable（有 .then 方法）
        napi_value thenFunc;
        napi_get_named_property(env, result, "then", &thenFunc);
        napi_valuetype thenType;
        napi_typeof(env, thenFunc, &thenType);

        if (thenType == napi_function) {
          // 异步回调：通过 .then() 获取 resolve 值
          napi_value resolveCallback;
          napi_create_function(env, "onResolved", NAPI_AUTO_LENGTH,
                               OnMousePromiseResolved, nullptr, &resolveCallback);
          napi_call_function(env, result, thenFunc, 1, &resolveCallback, nullptr);
        } else {
          // 同步回调：直接检查 shouldBlock
          CheckMouseShouldBlock(env, result);
        }
      }
    }
  }
}

// Swift 鼠标回调 -> 推送到线程安全队列
void OnMouseEvent(const char *eventType) {
  if (mouseTsfn != nullptr && eventType != nullptr) {
    char *copy = strdup(eventType);
    napi_call_threadsafe_function(mouseTsfn, copy, napi_tsfn_nonblocking);
  }
}

// 启动鼠标监控
Napi::Value StartMouseMonitor(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (!LoadSwiftLibrary(env)) {
    return env.Undefined();
  }

  // 参数1：buttonType（字符串）
  if (info.Length() < 1 || !info[0].IsString()) {
    Napi::TypeError::New(
        env, "Expected buttonType as first argument (string)")
        .ThrowAsJavaScriptException();
    return env.Undefined();
  }

  // 参数2：longPressMs（数字）
  if (info.Length() < 2 || !info[1].IsNumber()) {
    Napi::TypeError::New(env,
                         "Expected longPressMs as second argument (number)")
        .ThrowAsJavaScriptException();
    return env.Undefined();
  }

  // 参数3：callback（函数）
  if (info.Length() < 3 || !info[2].IsFunction()) {
    Napi::TypeError::New(env,
                         "Expected callback function as third argument")
        .ThrowAsJavaScriptException();
    return env.Undefined();
  }

  if (mouseTsfn != nullptr) {
    Napi::Error::New(env, "Mouse monitor already started")
        .ThrowAsJavaScriptException();
    return env.Undefined();
  }

  std::string buttonType = info[0].As<Napi::String>().Utf8Value();
  int longPressMs = info[1].As<Napi::Number>().Int32Value();

  napi_value callback = info[2];
  napi_value resource_name;
  napi_create_string_utf8(env, "MouseCallback", NAPI_AUTO_LENGTH,
                          &resource_name);

  napi_create_threadsafe_function(env, callback, nullptr, resource_name, 0, 1,
                                  nullptr, nullptr, nullptr, CallMouseJs,
                                  &mouseTsfn);

  startMouseMonitorFunc(buttonType.c_str(), longPressMs, OnMouseEvent);

  return env.Undefined();
}

// 停止鼠标监控
Napi::Value StopMouseMonitor(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (stopMouseMonitorFunc != nullptr) {
    stopMouseMonitorFunc();
  }

  if (mouseTsfn != nullptr) {
    napi_release_threadsafe_function(mouseTsfn, napi_tsfn_release);
    mouseTsfn = nullptr;
  }

  return env.Undefined();
}

// 在主线程调用 JS 回调（取色器结果）
void CallColorPickerJs(napi_env env, napi_value js_callback, void *context,
                       void *data) {
  if (env != nullptr && js_callback != nullptr && data != nullptr) {
    char *jsonStr = static_cast<char *>(data);
    Napi::Env napiEnv(env);
    Napi::Object result = Napi::Object::New(napiEnv);

    std::string jsonString(jsonStr);
    free(jsonStr);

    // 解析 "success":true/false
    if (jsonString.find("\"success\":true") != std::string::npos) {
      result.Set("success", Napi::Boolean::New(napiEnv, true));
    } else {
      result.Set("success", Napi::Boolean::New(napiEnv, false));
    }

    // 解析 "hex":"#XXXXXX"
    size_t hexPos = jsonString.find("\"hex\":\"");
    if (hexPos != std::string::npos) {
      size_t start = hexPos + 7;
      size_t end = jsonString.find("\"", start);
      if (end != std::string::npos) {
        std::string hex = jsonString.substr(start, end - start);
        result.Set("hex", Napi::String::New(napiEnv, hex));
      }
    } else {
      result.Set("hex", napiEnv.Null());
    }

    napi_value global;
    napi_get_global(env, &global);
    napi_value resultValue = result;
    napi_call_function(env, global, js_callback, 1, &resultValue, nullptr);
  }
}

// Swift 取色器回调 -> 推送到线程安全队列
void OnColorPicked(const char *jsonStr) {
  if (colorPickerTsfn != nullptr && jsonStr != nullptr) {
    char *jsonCopy = strdup(jsonStr);
    napi_call_threadsafe_function(colorPickerTsfn, jsonCopy,
                                  napi_tsfn_nonblocking);
  }
}

// 启动取色器
Napi::Value StartColorPicker(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (!LoadSwiftLibrary(env)) {
    return env.Undefined();
  }

  if (info.Length() < 1 || !info[0].IsFunction()) {
    Napi::TypeError::New(env, "Expected a callback function")
        .ThrowAsJavaScriptException();
    return env.Undefined();
  }

  if (colorPickerTsfn != nullptr) {
    Napi::Error::New(env, "Color picker already active")
        .ThrowAsJavaScriptException();
    return env.Undefined();
  }

  napi_value callback = info[0];
  napi_value resource_name;
  napi_create_string_utf8(env, "ColorPickerCallback", NAPI_AUTO_LENGTH,
                          &resource_name);

  napi_create_threadsafe_function(env, callback, nullptr, resource_name, 0, 1,
                                  nullptr, nullptr, nullptr, CallColorPickerJs,
                                  &colorPickerTsfn);

  startColorPickerFunc(OnColorPicked);

  return env.Undefined();
}

// 设置剪贴板文件列表
Napi::Value SetClipboardFiles(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (!LoadSwiftLibrary(env)) {
    return Napi::Boolean::New(env, false);
  }

  if (info.Length() < 1 || !info[0].IsArray()) {
    Napi::TypeError::New(env, "Expected array of file paths as first argument")
        .ThrowAsJavaScriptException();
    return Napi::Boolean::New(env, false);
  }

  Napi::Array arr = info[0].As<Napi::Array>();
  if (arr.Length() == 0) {
    return Napi::Boolean::New(env, false);
  }

  // 将路径数组拼接为换行符分隔的字符串
  std::string paths;
  for (uint32_t i = 0; i < arr.Length(); i++) {
    Napi::Value item = arr.Get(i);
    std::string p;
    if (item.IsString()) {
      p = item.As<Napi::String>().Utf8Value();
    } else if (item.IsObject()) {
      Napi::Object obj = item.As<Napi::Object>();
      if (obj.Has("path") && obj.Get("path").IsString()) {
        p = obj.Get("path").As<Napi::String>().Utf8Value();
      }
    }
    if (!p.empty()) {
      if (!paths.empty()) paths += "\n";
      paths += p;
    }
  }

  if (paths.empty()) {
    return Napi::Boolean::New(env, false);
  }

  int success = setClipboardFilesFunc(paths.c_str());
  return Napi::Boolean::New(env, success == 1);
}

// Unicode 字符输入
Napi::Value UnicodeType(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (!LoadSwiftLibrary(env)) {
    return Napi::Boolean::New(env, false);
  }

  if (info.Length() < 1 || !info[0].IsString()) {
    Napi::TypeError::New(env, "Expected text as first argument (string)")
        .ThrowAsJavaScriptException();
    return Napi::Boolean::New(env, false);
  }

  std::string text = info[0].As<Napi::String>().Utf8Value();
  int success = unicodeTypeFunc(text.c_str());
  return Napi::Boolean::New(env, success == 1);
}

class FileIconWorker : public Napi::AsyncWorker {
public:
  FileIconWorker(const std::string &input, Napi::Env env,
                 Napi::Promise::Deferred deferred)
      : Napi::AsyncWorker(env), input_(input), deferred_(deferred) {}

  ~FileIconWorker() override {
    if (data_ != nullptr) {
      free(data_);
      data_ = nullptr;
    }
  }

  void Execute() override {
    if (fetchFileIconFunc == nullptr) {
      SetError("fetchFileIcon is not available");
      return;
    }

    size_t length = 0;
    void *result = fetchFileIconFunc(input_.c_str(), &length);
    if (result == nullptr || length == 0) {
      SetError("get file icon failed");
      return;
    }

    data_ = result;
    length_ = length;
  }

  void OnOK() override {
    Napi::Buffer<char> buffer = Napi::Buffer<char>::Copy(
        Env(), reinterpret_cast<const char *>(data_), length_);
    deferred_.Resolve(buffer);
  }

  void OnError(const Napi::Error &e) override { deferred_.Reject(e.Value()); }

private:
  std::string input_;
  void *data_ = nullptr;
  size_t length_ = 0;
  Napi::Promise::Deferred deferred_;
};

Napi::Value GetFileIcon(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (!LoadSwiftLibrary(env)) {
    return env.Undefined();
  }

  if (info.Length() < 1 || !info[0].IsString()) {
    Napi::TypeError::New(env, "Expected file path or type as first argument (string)")
        .ThrowAsJavaScriptException();
    return env.Undefined();
  }

  std::string input = info[0].As<Napi::String>().Utf8Value();
  if (input.empty()) {
    Napi::TypeError::New(env, "Expected non-empty file path or type")
        .ThrowAsJavaScriptException();
    return env.Undefined();
  }

  auto deferred = Napi::Promise::Deferred::New(env);
  auto *worker = new FileIconWorker(input, env, deferred);
  worker->Queue();
  return deferred.Promise();
}

// 停止取色器
Napi::Value StopColorPicker(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (stopColorPickerFunc != nullptr) {
    stopColorPickerFunc();
  }

  if (colorPickerTsfn != nullptr) {
    napi_release_threadsafe_function(colorPickerTsfn, napi_tsfn_release);
    colorPickerTsfn = nullptr;
  }

  return env.Undefined();
}

/**
 * 获取所有打开的 Finder 窗口的结构化信息。
 */
Napi::Value GetAllExplorerWindows(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (!LoadSwiftLibrary(env)) {
    return env.Undefined();
  }

  if (getAllFinderWindowsFunc == nullptr) {
    Napi::Error::New(env, "getAllFinderWindows is not available")
        .ThrowAsJavaScriptException();
    return env.Undefined();
  }

  char *jsonResult = getAllFinderWindowsFunc();
  if (jsonResult == nullptr) {
    return Napi::Array::New(env, 0);
  }

  std::string jsonStr(jsonResult);
  free(jsonResult);
  return ParseJsonValue(env, jsonStr);
}

/**
 * 设置 Finder 或文件选择对话框等文件定位窗口的地址。
 *
 * 第一个参数接受 bundleId 字符串或 pid 数字，C++ 层统一转为字符串传给 Swift；
 * Swift 会限制目标为 Finder 或常见文件选择对话框所属应用，避免修改普通浏览器地址栏。
 *
 * @returns boolean - 地址设置成功返回 true，目标不支持或系统权限不足返回 false
 */
Napi::Value SetAddressBar(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (!LoadSwiftLibrary(env)) {
    return Napi::Boolean::New(env, false);
  }

  if (setAddressBarFunc == nullptr) {
    Napi::Error::New(env, "setAddressBar is not available")
        .ThrowAsJavaScriptException();
    return Napi::Boolean::New(env, false);
  }

  if (info.Length() < 2 || (!info[0].IsString() && !info[0].IsNumber() && !info[0].IsObject()) || !info[1].IsString()) {
    Napi::TypeError::New(env, "target (object, bundleId or pid) and address (string) are required")
        .ThrowAsJavaScriptException();
    return Napi::Boolean::New(env, false);
  }

  std::string target;
  if (info[0].IsString()) {
    target = info[0].As<Napi::String>().Utf8Value();
  } else if (info[0].IsNumber()) {
    target = std::to_string(info[0].As<Napi::Number>().Int64Value());
  } else {
    Napi::Object json = env.Global().Get("JSON").As<Napi::Object>();
    Napi::Function stringify = json.Get("stringify").As<Napi::Function>();
    target = stringify.Call(json, {info[0]}).As<Napi::String>().Utf8Value();
  }

  std::string address = info[1].As<Napi::String>().Utf8Value();
  if (target.empty() || address.empty()) {
    return Napi::Boolean::New(env, false);
  }

  int success = setAddressBarFunc(target.c_str(), address.c_str());
  return Napi::Boolean::New(env, success == 1);
}

// ==================== 区域截图（macOS，Swift 实现见 src/screenshot/macos/ScreenshotMac.swift）====================

// 在主线程调用 JS 回调（截图结果）：解析 Swift 会话出口的结果 JSON 并构造契约对象。
// 契约字段与 Windows CallScreenshotJs 一致：success=true 时输出
// x/y/x2/y2/width/height/base64；success=false 时仅输出 success 与可选 error
//（macOS 在既有契约上新增的可选字段，如屏幕录制权限不足），不改既有字段。
// data 所有权归本函数（strdup 副本，进入时释放）。
void CallScreenshotJs(napi_env env, napi_value js_callback, void *context,
                      void *data) {
  if (env != nullptr && js_callback != nullptr && data != nullptr) {
    char *jsonStr = static_cast<char *>(data);
    Napi::Env napiEnv(env);
    std::string jsonString(jsonStr);
    free(jsonStr);

    Napi::Object result = Napi::Object::New(napiEnv);

    Napi::Value parsed = ParseJsonValue(napiEnv, jsonString);
    bool success = false;
    if (parsed.IsObject()) {
      Napi::Object source = parsed.As<Napi::Object>();
      if (source.Has("success") && source.Get("success").IsBoolean()) {
        success = source.Get("success").As<Napi::Boolean>().Value();
      }

      result.Set("success", Napi::Boolean::New(napiEnv, success));

      if (success) {
        // 数值字段缺省 0、base64 缺省空串，保证契约字段齐全
        const char *numFields[] = {"x", "y", "x2", "y2", "width", "height"};
        for (const char *fieldName : numFields) {
          int value = 0;
          if (source.Has(fieldName) && source.Get(fieldName).IsNumber()) {
            value = source.Get(fieldName).As<Napi::Number>().Int32Value();
          }
          result.Set(fieldName, Napi::Number::New(napiEnv, value));
        }
        std::string base64;
        if (source.Has("base64") && source.Get("base64").IsString()) {
          base64 = source.Get("base64").As<Napi::String>().Utf8Value();
        }
        result.Set("base64", Napi::String::New(napiEnv, base64));
      } else if (source.Has("error") && source.Get("error").IsString()) {
        result.Set("error", source.Get("error").As<Napi::String>());
      }
    } else {
      // 非对象 JSON（理论不可达，Swift 出口恒产出合法 JSON）：按失败收口
      result.Set("success", Napi::Boolean::New(napiEnv, false));
    }

    napi_value global;
    napi_get_global(env, &global);
    napi_value resultValue = result;
    napi_call_function(env, global, js_callback, 1, &resultValue, nullptr);
  }
}

// 统一发射口（对齐 Windows session_windows.cpp 的 EmitScreenshotResult）：
// Swift 会话出口的结果 JSON 经 screenshotTsfn 回传 JS。守卫：TSFN 未就绪或
// napi_tsfn_nonblocking 因队列满返回非 napi_ok 时，自行释放分配的副本防泄漏
//（CallScreenshotJs 只在成功入队时才 free）。
void EmitScreenshotResult(const char *jsonStr) {
  if (screenshotTsfn == nullptr || jsonStr == nullptr) {
    return;
  }
  char *jsonCopy = strdup(jsonStr);
  if (jsonCopy == nullptr) {
    return;
  }
  if (napi_call_threadsafe_function(screenshotTsfn, jsonCopy,
                                    napi_tsfn_nonblocking) != napi_ok) {
    // 入队失败：回调不会取走所有权，自行释放防泄漏
    free(jsonCopy);
  }
}

// 会话出口统一收口：释放截图会话 TSFN 并置空（进程唯一释放点，保证 Node 优雅退出）。
// 前提：Swift 会话出口恰好回调一次（成功/失败均必达——FailFast 语义），释放时已无
// 后续发射点；释放后已入队的结果仍会送达 JS（与 Windows ReleaseScreenshotTsfn 一致）。
void ReleaseScreenshotTsfn() {
  if (screenshotTsfn != nullptr) {
    napi_release_threadsafe_function(screenshotTsfn, napi_tsfn_release);
    screenshotTsfn = nullptr;
  }
}

// Swift 截图会话出口回调（注册给 startRegionCaptureWithPrimedFrame；每会话恰好调用
// 一次，任何初始化/执行失败都由 Swift FailFast 保证走到此处）：先经统一发射口把结果
// 回传 JS，再释放 TSFN 并复位进行中标志，允许下一次 start（时序对齐 Windows 捕获线程末尾）。
void OnScreenshotResult(const char *jsonStr) {
  EmitScreenshotResult(jsonStr);
  ReleaseScreenshotTsfn();
  g_screenshotInProgress = false;
}

// 供 JS 主动触发的整屏预抓帧（对齐 Windows PrimeScreenshotFrame 导出）。
// 返回 boolean：true 抓帧成功；false 失败（无屏幕录制权限或抓帧失败）。
Napi::Value PrimeScreenshotFrame(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (!LoadSwiftLibrary(env)) {
    return Napi::Boolean::New(env, false);
  }

  const bool success = primeScreenshotFrameFunc() == 1;
  ZLOG_DEBUG("screenshot", "prime frame -> %d", success ? 1 : 0);
  return Napi::Boolean::New(env, success);
}

// 启动区域截图（macOS 最小闭环：权限预检 → 整屏底图 → PNG → 剪贴板 → 回调）。
// 参数解析对齐 Windows session_windows.cpp：回调函数 + 可选选项对象
// autoConfirm / usePrimedFrame 默认 true，longCapture.interval 范围 50~2000ms。
Napi::Value StartRegionCaptureWithPrimedFrame(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (!LoadSwiftLibrary(env)) {
    return env.Undefined();
  }

  // 重入保护（对齐 Windows g_isCapturing）：会话进行中再次 start 直接抛错
  if (g_screenshotInProgress) {
    ZLOG_WARN("screenshot", "start requested while a session is already in progress");
    Napi::Error::New(env, "Screenshot already in progress")
        .ThrowAsJavaScriptException();
    return env.Undefined();
  }

  bool autoConfirm = true;
  bool usePrimedFrame = true;
  int lcInterval = 250;
  bool hasCallback = false;
  Napi::Function callback;
  for (size_t i = 0; i < info.Length(); i++) {
    if (info[i].IsFunction()) {
      callback = info[i].As<Napi::Function>();
      hasCallback = true;
    } else if (info[i].IsObject()) {
      Napi::Object opts = info[i].As<Napi::Object>();
      if (opts.Has("autoConfirm")) {
        Napi::Value v = opts.Get("autoConfirm");
        if (v.IsBoolean()) {
          autoConfirm = v.As<Napi::Boolean>().Value();
        }
      }
      const auto primed = opts.Get("usePrimedFrame");
      if (primed.IsBoolean()) {
        usePrimedFrame = primed.As<Napi::Boolean>().Value();
      }
      if (opts.Has("longCapture")) {
        Napi::Value v = opts.Get("longCapture");
        if (v.IsObject()) {
          Napi::Object lc = v.As<Napi::Object>();
          if (lc.Has("interval")) {
            Napi::Value t = lc.Get("interval");
            if (t.IsNumber()) {
              int iv = t.As<Napi::Number>().Int32Value();
              if (iv >= 50 && iv <= 2000) lcInterval = iv;
            }
          }
        }
      }
    }
  }

  if (!hasCallback) {
    Napi::TypeError::New(env, "Callback must be a function")
        .ThrowAsJavaScriptException();
    return env.Undefined();
  }

  // 创建截图 TSFN（queue 0/1，对齐 Windows 会话模型；会话出口统一释放）
  napi_value resource_name;
  napi_create_string_utf8(env, "ScreenshotCallback", NAPI_AUTO_LENGTH,
                          &resource_name);
  napi_status status = napi_create_threadsafe_function(
      env, callback, nullptr, resource_name, 0, 1, nullptr, nullptr, nullptr,
      CallScreenshotJs, &screenshotTsfn);
  if (status != napi_ok) {
    ZLOG_ERROR("screenshot", "create threadsafe function failed");
    Napi::Error::New(env, "Failed to create threadsafe function")
        .ThrowAsJavaScriptException();
    return env.Undefined();
  }

  // 组装 options JSON 传给 Swift（钳制已在上方完成，Swift 侧二次校验兜底）
  std::string optionsJson = std::string("{\"autoConfirm\":") +
                            (autoConfirm ? "true" : "false") +
                            ",\"usePrimedFrame\":" + (usePrimedFrame ? "true" : "false") +
                            ",\"longCapture\":{\"interval\":" +
                            std::to_string(lcInterval) +
                            "}}";

  g_screenshotInProgress = true;
  ZLOG_INFO("screenshot", "capture session requested (autoConfirm=%d, longCaptureInterval=%dms)",
            autoConfirm ? 1 : 0, lcInterval);
  int accepted = startRegionCaptureFunc(optionsJson.c_str(), OnScreenshotResult);
  if (accepted != 1) {
    // Swift 拒绝受理（重入兜底/参数非法）：回滚会话状态，保证下次 start 可用；
    // 此路径 Swift 不会回调，TSFN 必须就地释放防泄漏
    ZLOG_WARN("screenshot", "swift rejected capture session");
    ReleaseScreenshotTsfn();
    g_screenshotInProgress = false;
  }

  return env.Undefined();
}

// 中止进行中的长截图滚动捕获（对齐 Windows AbortLongCapture 导出）。
// 仅设置锁内中止标记：无长截图会话时为安全 no-op。
Napi::Value AbortLongCapture(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  if (!LoadSwiftLibrary(env)) {
    return env.Undefined();
  }

  if (abortLongCaptureFunc != nullptr) {
    abortLongCaptureFunc();
  }

  return env.Undefined();
}

/**
 * 让 Electron 主进程内的窗口使用 AppKit 的外轮廓遮罩。
 * @param info Node-API 调用上下文。
 * @returns AppKit 实现已生效时返回 true，运行时不兼容时返回 false。
 */
static Napi::Value UseAppKitWindowCornerMask(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();

  // 窗口类的实现需要在 AppKit 主线程上、创建窗口前修改。
  if (!pthread_main_np()) {
    return Napi::Boolean::New(env, false);
  }
  Class windowClass = objc_lookUpClass("ElectronNSWindow");
  if (!windowClass) {
    return Napi::Boolean::New(env, false);
  }

  // 只替换 Electron 自己的覆盖，避免修改继承的 AppKit 方法。
  SEL selector = sel_registerName("_cornerMask");
  Method electronMask = class_getInstanceMethod(windowClass, selector);
  Method appKitMask =
      class_getInstanceMethod(class_getSuperclass(windowClass), selector);
  if (!electronMask || !appKitMask || electronMask == appKitMask ||
      std::strcmp(method_getTypeEncoding(electronMask),
                  method_getTypeEncoding(appKitMask)) != 0) {
    return Napi::Boolean::New(env, false);
  }

  // 直接使用父类实现，让 AppKit 识别自己的遮罩实现。
  IMP appKitImplementation = method_getImplementation(appKitMask);
  if (method_getImplementation(electronMask) != appKitImplementation) {
    method_setImplementation(electronMask, appKitImplementation);
  }
  return Napi::Boolean::New(env, true);
}

/**
 * 解析 Swift 返回的 JSON 文本为 N-API 对象。
 * @param env 当前 Node-API 环境。
 * @param jsonText Swift 返回的 JSON 字符串。
 * @returns 解析后的 JS 值；解析失败时返回带错误信息的普通对象。
 */
static Napi::Value ParseSwiftJsonResult(Napi::Env env, const std::string &jsonText) {
  Napi::Object jsonObj = env.Global().Get("JSON").As<Napi::Object>();
  Napi::Function parseFn = jsonObj.Get("parse").As<Napi::Function>();
  Napi::Value parsed = parseFn.Call(jsonObj, {Napi::String::New(env, jsonText)});
  if (env.IsExceptionPending()) {
    env.GetAndClearPendingException();
    Napi::Object fallback = Napi::Object::New(env);
    fallback.Set("success", Napi::Boolean::New(env, false));
    fallback.Set("itemCount", Napi::Number::New(env, -1));
    fallback.Set("totalSize", Napi::Number::New(env, -1));
    fallback.Set("error", Napi::String::New(env, "Failed to parse native trash JSON response"));
    return fallback;
  }
  return parsed;
}

/**
 * 在后台线程调用 Swift 查询 macOS 废纸篓状态，避免阻塞主线程。
 */
class MacQueryTrashWorker : public Napi::AsyncWorker {
 public:
  /**
   * 构造 macOS 废纸篓查询后台任务。
   * @param env 当前 Node-API 环境。
   * @param deferred 用于回传结果的 Promise Deferred。
   * @param fn Swift 侧导出的 queryTrash 函数指针。
   * @returns 无返回值。
   */
  MacQueryTrashWorker(Napi::Env env, Napi::Promise::Deferred deferred, QueryTrashFunc fn)
      : Napi::AsyncWorker(env), deferred_(deferred), fn_(fn) {}

  /**
   * 在后台线程执行 Swift 查询并回收其分配的 JSON 缓冲区。
   * @returns 无返回值。
   */
  void Execute() override {
    char *raw = fn_();
    if (raw != nullptr) {
      json_.assign(raw);
      std::free(raw);
    } else {
      json_ = "{\"success\":false,\"itemCount\":-1,\"totalSize\":-1,\"error\":\"queryTrash returned null\"}";
    }
  }

  /**
   * 在 JS 线程解析 JSON 并兑现查询 Promise。
   * @returns 无返回值。
   */
  void OnOK() override {
    deferred_.Resolve(ParseSwiftJsonResult(Env(), json_));
  }

  /**
   * 后台任务执行异常时拒绝查询 Promise。
   * @param error 后台任务捕获到的异常。
   * @returns 无返回值。
   */
  void OnError(const Napi::Error &error) override {
    ZLOG_ERROR("trash", "queryTrash worker rejected: %s", error.Message().c_str());
    deferred_.Reject(error.Value());
  }

 private:
  Napi::Promise::Deferred deferred_;
  QueryTrashFunc fn_;
  std::string json_;
};

/**
 * 在后台线程调用 Swift 清倒 macOS 废纸篓，避免大文件清理阻塞主线程。
 */
class MacEmptyTrashWorker : public Napi::AsyncWorker {
 public:
  /**
   * 构造 macOS 废纸篓清倒后台任务。
   * @param env 当前 Node-API 环境。
   * @param deferred 用于回传结果的 Promise Deferred。
   * @param fn Swift 侧导出的 emptyTrash 函数指针。
   * @param noConfirmation 兼容保留的确认位参数。
   * @returns 无返回值。
   */
  MacEmptyTrashWorker(Napi::Env env, Napi::Promise::Deferred deferred, EmptyTrashFunc fn,
                      int32_t noConfirmation)
      : Napi::AsyncWorker(env),
        deferred_(deferred),
        fn_(fn),
        noConfirmation_(noConfirmation) {}

  /**
   * 在后台线程执行 Swift 清倒并回收其分配的 JSON 缓冲区。
   * @returns 无返回值。
   */
  void Execute() override {
    char *raw = fn_(noConfirmation_);
    if (raw != nullptr) {
      json_.assign(raw);
      std::free(raw);
    } else {
      json_ = "{\"success\":false,\"alreadyEmpty\":false,\"itemCount\":-1,\"totalSize\":-1,\"error\":\"emptyTrash returned null\"}";
    }
  }

  /**
   * 在 JS 线程解析 JSON 并兑现清倒 Promise。
   * @returns 无返回值。
   */
  void OnOK() override {
    deferred_.Resolve(ParseSwiftJsonResult(Env(), json_));
  }

  /**
   * 后台任务执行异常时拒绝清倒 Promise。
   * @param error 后台任务捕获到的异常。
   * @returns 无返回值。
   */
  void OnError(const Napi::Error &error) override {
    ZLOG_ERROR("trash", "emptyTrash worker rejected: %s", error.Message().c_str());
    deferred_.Reject(error.Value());
  }

 private:
  Napi::Promise::Deferred deferred_;
  EmptyTrashFunc fn_;
  int32_t noConfirmation_;
  std::string json_;
};

/**
 * 检测当前加载的 Swift 动态库是否真实导出废纸篓查询与清倒符号。
 * @param info Node-API 调用上下文。
 * @returns 两个符号均可用时返回 true，旧版 dylib 缺失符号时返回 false。
 */
static Napi::Value IsTrashSupported(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();
  const bool supported =
      LoadSwiftLibrary(env) && queryTrashFunc != nullptr && emptyTrashFunc != nullptr;
  return Napi::Boolean::New(env, supported);
}

/**
 * 异步查询 macOS 废纸篓项目数。
 * @param info Node-API 调用上下文。
 * @returns 解析为查询结果对象的 Promise。
 */
static Napi::Value QueryTrash(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();
  Napi::Promise::Deferred deferred = Napi::Promise::Deferred::New(env);

  if (!LoadSwiftLibrary(env) || queryTrashFunc == nullptr) {
    Napi::Object result = Napi::Object::New(env);
    result.Set("success", Napi::Boolean::New(env, false));
    result.Set("unsupported", Napi::Boolean::New(env, true));
    result.Set("itemCount", Napi::Number::New(env, -1));
    result.Set("totalSize", Napi::Number::New(env, -1));
    result.Set("error", Napi::String::New(env, "queryTrash is not available in current Swift library"));
    deferred.Resolve(result);
    return deferred.Promise();
  }

  auto *worker = new MacQueryTrashWorker(env, deferred, queryTrashFunc);
  worker->Queue();
  return deferred.Promise();
}

/**
 * 异步清倒 macOS 废纸篓。
 * @param info 可选传入 `{ noConfirmation }` 选项对象。
 * @returns 解析为清倒结果对象的 Promise。
 * @throws 参数类型非法时抛出 TypeError。
 */
static Napi::Value EmptyTrash(const Napi::CallbackInfo &info) {
  Napi::Env env = info.Env();
  bool noConfirmation = true;

  if (info.Length() > 0 && !info[0].IsUndefined() && !info[0].IsNull()) {
    if (!info[0].IsObject() || info[0].IsArray()) {
      Napi::TypeError::New(env, "options must be an object").ThrowAsJavaScriptException();
      return env.Undefined();
    }
    Napi::Object options = info[0].As<Napi::Object>();
    Napi::Value noConfirmVal = options.Get("noConfirmation");
    if (!noConfirmVal.IsUndefined() && !noConfirmVal.IsNull()) {
      if (!noConfirmVal.IsBoolean()) {
        Napi::TypeError::New(env, "noConfirmation must be a boolean").ThrowAsJavaScriptException();
        return env.Undefined();
      }
      noConfirmation = noConfirmVal.As<Napi::Boolean>().Value();
    }
  }

  Napi::Promise::Deferred deferred = Napi::Promise::Deferred::New(env);
  if (!LoadSwiftLibrary(env) || emptyTrashFunc == nullptr) {
    Napi::Object result = Napi::Object::New(env);
    result.Set("success", Napi::Boolean::New(env, false));
    result.Set("unsupported", Napi::Boolean::New(env, true));
    result.Set("alreadyEmpty", Napi::Boolean::New(env, false));
    result.Set("itemCount", Napi::Number::New(env, -1));
    result.Set("totalSize", Napi::Number::New(env, -1));
    result.Set("error", Napi::String::New(env, "emptyTrash is not available in current Swift library"));
    deferred.Resolve(result);
    return deferred.Promise();
  }

  auto *worker = new MacEmptyTrashWorker(env, deferred, emptyTrashFunc, noConfirmation ? 1 : 0);
  worker->Queue();
  return deferred.Promise();
}

// 模块初始化
Napi::Object Init(Napi::Env env, Napi::Object exports) {
  // 应用 ZTOOLS_LOG_LEVEL 环境变量（须在其他日志写入前调用）
  ztools_log::InitFromEnv();
  ZLOG_INFO("core", "=== ztools_native loaded (pid=%u, darwin) ===", ztools_log::ProcessId());
  ZLOG_DEBUG("core", "log file: %s", ztools_log::FilePath().c_str());
  exports.Set("startMonitor", Napi::Function::New(env, StartMonitor));
  exports.Set("stopMonitor", Napi::Function::New(env, StopMonitor));
  exports.Set("pauseMonitor", Napi::Function::New(env, PauseMonitor));
  exports.Set("resumeMonitor", Napi::Function::New(env, ResumeMonitor));
  exports.Set("setClipboardPollingBoost",
              Napi::Function::New(env, SetClipboardPollingBoost));
  exports.Set("startWindowMonitor",
              Napi::Function::New(env, StartWindowMonitor));
  exports.Set("stopWindowMonitor", Napi::Function::New(env, StopWindowMonitor));
  exports.Set("getActiveWindow", Napi::Function::New(env, GetActiveWindow));
  exports.Set("activateWindow", Napi::Function::New(env, ActivateWindow));
  exports.Set("useAppKitWindowCornerMask",
              Napi::Function::New(env, UseAppKitWindowCornerMask));
  exports.Set("simulatePaste", Napi::Function::New(env, SimulatePaste));
  exports.Set("simulateKeyboardTap",
              Napi::Function::New(env, SimulateKeyboardTap));
  exports.Set("simulateMouseMove",
              Napi::Function::New(env, SimulateMouseMove));
  exports.Set("simulateMouseClick",
              Napi::Function::New(env, SimulateMouseClick));
  exports.Set("simulateMouseDoubleClick",
              Napi::Function::New(env, SimulateMouseDoubleClick));
  exports.Set("simulateMouseRightClick",
              Napi::Function::New(env, SimulateMouseRightClick));
  exports.Set("startMouseMonitor",
              Napi::Function::New(env, StartMouseMonitor));
  exports.Set("stopMouseMonitor", Napi::Function::New(env, StopMouseMonitor));
  exports.Set("startColorPicker",
              Napi::Function::New(env, StartColorPicker));
  exports.Set("stopColorPicker", Napi::Function::New(env, StopColorPicker));
  exports.Set("unicodeType", Napi::Function::New(env, UnicodeType));
  exports.Set("setClipboardFiles", Napi::Function::New(env, SetClipboardFiles));
  exports.Set("getFileIcon", Napi::Function::New(env, GetFileIcon));
  exports.Set("getAllExplorerWindows", Napi::Function::New(env, GetAllExplorerWindows));
  exports.Set("setAddressBar", Napi::Function::New(env, SetAddressBar));
  exports.Set("isTrashSupported", Napi::Function::New(env, IsTrashSupported));
  exports.Set("queryTrash", Napi::Function::New(env, QueryTrash));
  exports.Set("emptyTrash", Napi::Function::New(env, EmptyTrash));
  exports.Set("getSelectedContent", Napi::Function::New(env, GetSelectedContent));
  exports.Set("getSelectedContentAsync", Napi::Function::New(env, GetSelectedContentAsync));
  exports.Set("areModifierKeysPressed", Napi::Function::New(env, AreModifierKeysPressed));
  exports.Set("primeScreenshotFrame", Napi::Function::New(env, PrimeScreenshotFrame));
  exports.Set("startRegionCaptureWithPrimedFrame",
              Napi::Function::New(env, StartRegionCaptureWithPrimedFrame));
  exports.Set("abortLongCapture", Napi::Function::New(env, AbortLongCapture));
  // Provider 桥接：让原生层（任意 native 线程）调用 JS 侧注册的方法
  exports.Set("startProviderBridge",
              Napi::Function::New(env, ztools_provider_bridge::StartProviderBridge));
  exports.Set("stopProviderBridge",
              Napi::Function::New(env, ztools_provider_bridge::StopProviderBridge));
  exports.Set("resolveProviderBridge",
              Napi::Function::New(env, ztools_provider_bridge::ResolveProviderBridge));
  exports.Set("rejectProviderBridge",
              Napi::Function::New(env, ztools_provider_bridge::RejectProviderBridge));
  exports.Set("isProviderBridgeReady",
              Napi::Function::New(env, ztools_provider_bridge::IsProviderBridgeReady));
  exports.Set("invokeProviderFromNative",
              Napi::Function::New(env, ztools_provider_bridge::InvokeProviderFromNative));
  exports.Set("invokeProviderAsyncFromNative",
              Napi::Function::New(env, ztools_provider_bridge::InvokeProviderAsyncFromNative));
  exports.Set("cancelProviderAsyncFromNative",
              Napi::Function::New(env, ztools_provider_bridge::CancelProviderAsyncFromNative));
  // 日志管理：等级查询/设置、日志文件路径、JS 侧写入同一日志文件
  ztools_log_binding::Register(env, exports);
  return exports;
}

NODE_API_MODULE(ztools_native, Init)
