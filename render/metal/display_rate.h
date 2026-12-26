// The highest rate of the display that shows a layer. Objective-C++ only.
//
// AppKit's classes are looked up by name, so nothing has to link AppKit; the window library already
// loads it. NSScreen may only be asked on the main thread, so the answer arrives a little later.
#pragma once

#import <AppKit/AppKit.h>
#import <QuartzCore/CAMetalLayer.h>

#include "core/frame_pacer.h"

namespace pgr4::metal {

inline void ReadDisplayRate(CALayer* layer) {
  NSScreen* screen = nil;
  for (CALayer* l = layer; l && !screen; l = l.superlayer) {
    id owner = l.delegate;
    if ([owner respondsToSelector:@selector(window)]) screen = ((NSView*)owner).window.screen;
  }
  if (!screen) screen = [NSClassFromString(@"NSScreen") mainScreen];
  const NSInteger rate = screen ? screen.maximumFramesPerSecond : 0;
  if (rate <= 0) return;
  display_rate.store(uint32_t(rate), std::memory_order_relaxed);
  display_variable.store(screen.maximumRefreshInterval > screen.minimumRefreshInterval * 1.01,
                         std::memory_order_relaxed);
}

// Any thread. Cheap enough for once a second: the window may move to another display.
inline void RequestDisplayRate(CALayer* layer) {
  dispatch_async(dispatch_get_main_queue(), ^{ ReadDisplayRate(layer); });
}

}  // namespace pgr4::metal
