#import <AppKit/AppKit.h>
#import <FSKit/FSKit.h>

int main(void) {
    @autoreleasepool {
        NSApplication *app = NSApplication.sharedApplication;
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        [app activate];
        NSAlert *help = [NSAlert new];
        help.messageText = @"Collab for Git";
        help.informativeText = @"Enable CollabFS in File System Extensions. In a running checkout, use git collab fskit followed by the path to an empty directory outside your repository.";
        [help addButtonWithTitle:@"Open Settings"];
        [help addButtonWithTitle:@"Close"];
        if ([help runModal] == NSAlertFirstButtonReturn) {
            if (@available(macOS 27, *))
                [FSClient.sharedInstance openFileSystemExtensionsSettings];
            else
                [NSWorkspace.sharedWorkspace openURL:[NSURL URLWithString:@"x-apple.systempreferences:com.apple.LoginItems-Settings.extension"]];
        }
    }
    return 0;
}
