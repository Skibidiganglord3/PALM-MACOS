#import <AppKit/AppKit.h>
#include "MacWindow.h"
void palmMacVideoWindow(void* nativeView,bool pinWithinHost){
 if(!nativeView||![NSThread isMainThread])return;
 NSView* view=(NSView*)nativeView;
 NSWindow* window=[view window];if(!window)return;
 [window setHidesOnDeactivate:NO];
 NSInteger level=(pinWithinHost&&[NSApp isActive])?NSFloatingWindowLevel:NSNormalWindowLevel;
 if([window level]!=level)[window setLevel:level];
}
