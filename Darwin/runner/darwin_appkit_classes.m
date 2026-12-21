#import "darwin_appkit.h"

#if TARGET_OS_IOS
#import <objc/runtime.h>
#include "darwin_internal.h"
#include <string.h>

@implementation NSResponder
- (BOOL)acceptsFirstResponder {
    return NO;
}

- (BOOL)becomeFirstResponder {
    return YES;
}

- (BOOL)resignFirstResponder {
    return YES;
}
@end

@implementation NSViewController
@end

typedef struct {
    const char *parent;
    const char *const *names;
} class_group;

#define CLASSES(...) {nullptr, (const char *const[]){__VA_ARGS__, nullptr}}
#define SUBCLASSES(base, ...) {#base, (const char *const[]){__VA_ARGS__, nullptr}}

static const struct {
    const char *path;
    const class_group *groups;
} frameworks[] = {
    {"/System/Library/Frameworks/AppKit.framework/AppKit", (const class_group[]){
        CLASSES("NSApplication", "NSCell", "NSClassSwapper", "NSColorWell", "NSControl", "NSCustomResource",
                "NSDocumentController", "NSIBObjectData", "NSMenuItem", "NSPredicateEditor", "NSResponder",
                "NSRuleEditor", "NSSplitView", "NSTableView", "NSToolbar", "NSToolbarItem", "NSUserInterfaceTheme",
                "NSView", "NSViewController", "NSWindow", "NSWindowTemplate", "NSWorkspace",
                "NSCollectionLayoutBoundarySupplementaryItem", "NSCollectionLayoutDimension",
                "NSCollectionLayoutGroup", "NSCollectionLayoutItem", "NSCollectionLayoutSection",
                "NSCollectionLayoutSize", "NSDataAsset", "NSLayoutManager", "NSMutableParagraphStyle",
                "NSParagraphStyle", "NSShadow", "NSTextContainer", "NSTextContentStorage", "NSTextLayoutManager",
                "NSTextLineFragment", "NSTextList", "NSTextRange", "NSTextSelection", "NSTextStorage", "NSTextTab",
                "UINibEncoder"),
        SUBCLASSES(NSObject, "NSAccessibilityElement", "NSAlert", "NSAlignmentFeedbackFilter", "NSAnimation",
                             "NSAnimationContext", "NSAppearance", "NSBezierPath", "NSBindingSelectionMarker",
                             "NSCollectionViewLayout", "NSCollectionViewLayoutAttributes",
                             "NSCollectionViewLayoutInvalidationContext", "NSColorList", "NSColorSpace",
                             "NSController", "NSCursor", "NSCustomObject", "NSDocument", "NSDraggingImageComponent",
                             "NSDraggingItem", "NSDraggingSession", "NSEvent", "NSFontDescriptor", "NSFontManager",
                             "NSGestureRecognizer", "NSGradient", "NSGraphicsContext", "NSGridCell", "NSGridColumn",
                             "NSGridRow", "NSHapticFeedbackManager", "NSIBHelpConnector",
                             "NSIBUserDefinedRuntimeAttributesConnector", "NSImage", "NSImageRep",
                             "NSImageSymbolConfiguration", "NSKeyBindingManager", "NSLayoutGuide", "NSMenu",
                             "NSMenuItemBadge", "NSNib", "NSNibAXAttributeConnector", "NSNibConnector",
                             "NSNibExternalObjectPlaceholder", "NSOpenGLPixelFormat", "NSPasteboard",
                             "NSPasteboardItem", "NSPredicateEditorRowTemplate", "NSPressureConfiguration",
                             "NSRunningApplication", "NSScreen", "NSScrollerImp", "NSScrollerImpPair",
                             "NSScrubberLayout", "NSSharingService", "NSSliderAccessory",
                             "NSSliderAccessoryBehavior", "NSSound", "NSSpellChecker", "NSSplitViewItem",
                             "NSStatusBar", "NSStoryboard", "NSStoryboardControllerPlaceholder", "NSTabViewItem",
                             "NSTableColumn", "NSTableViewStyleData", "NSTextAttachment", "NSTextFinder",
                             "NSTextInputContext", "NSTouchBar", "NSTouchBarItem", "NSTouchDevice", "NSTrackingArea",
                             "NSTreeNode", "NSViewCornerConfiguration", "NSViewCornerRadius",
                             "NSWorkspaceOpenConfiguration"),
        SUBCLASSES(UIColor, "NSColor"),
        SUBCLASSES(NSResponder, "NSDrawer", "NSPopover", "NSWindowController"),
        SUBCLASSES(NSViewController, "NSCollectionViewItem", "NSPageController", "NSSplitViewController",
                                     "NSTabViewController"),
        SUBCLASSES(NSAnimation, "NSViewAnimation"),
        SUBCLASSES(NSCell, "NSActionCell", "NSImageCell", "NSTextAttachmentCell"),
        SUBCLASSES(NSCollectionViewLayout, "NSCollectionViewFlowLayout", "NSCollectionViewGridLayout"),
        SUBCLASSES(NSColor, "NSCatalogColor"),
        SUBCLASSES(NSController, "NSObjectController", "NSUserDefaultsController"),
        SUBCLASSES(NSGestureRecognizer, "NSClickGestureRecognizer", "NSMagnificationGestureRecognizer",
                                        "NSPanGestureRecognizer", "NSPressGestureRecognizer",
                                        "NSPulseGestureRecognizer", "NSRotationGestureRecognizer"),
        SUBCLASSES(NSImageRep, "NSBitmapImageRep", "NSCachedImageRep", "NSCustomImageRep", "NSPDFImageRep"),
        SUBCLASSES(NSNibConnector, "NSNibAXRelationshipConnector", "NSNibAuxiliaryActionConnector",
                                   "NSNibBindingConnector", "NSNibControlConnector", "NSNibOutletConnector"),
        SUBCLASSES(NSScrubberLayout, "NSScrubberFlowLayout", "NSScrubberProportionalLayout"),
        SUBCLASSES(NSTextAttachment, "NSTokenAttachment"),
        SUBCLASSES(NSToolbarItem, "NSSearchToolbarItem", "NSToolbarFlexibleSpaceItem", "NSToolbarItemGroup",
                                  "NSToolbarSeparatorItem", "NSToolbarSpaceItem", "NSTrackingSeparatorToolbarItem"),
        SUBCLASSES(NSTouchBarItem, "NSButtonTouchBarItem", "NSColorPickerTouchBarItem", "NSCustomTouchBarItem",
                                   "NSGroupTouchBarItem", "NSPopoverTouchBarItem",
                                   "NSSharingServicePickerTouchBarItem", "NSSliderTouchBarItem",
                                   "NSSpaceTouchBarItem"),
        SUBCLASSES(NSView, "NSBannerView", "NSBox", "NSClipView", "NSCollectionView", "NSCustomView",
                           "NSGlassEffectView", "NSGridView", "NSOpenGLView", "NSProgressIndicator",
                           "NSScrollPocket", "NSScrollView", "NSScrubber", "NSStackView", "NSTabBar", "NSTabView",
                           "NSTableCellView", "NSTableHeaderView", "NSTableRowView", "NSText", "NSToolbarView",
                           "NSTouchBarItemContainerView", "NSTouchBarView", "NSVisualEffectView"),
        SUBCLASSES(NSViewCornerRadius, "_NSCornerRadius"),
        SUBCLASSES(NSWindow, "NSPanel"),
        SUBCLASSES(NSActionCell, "NSButtonCell", "NSDatePickerCell", "NSFormCell", "NSLevelIndicatorCell",
                                 "NSPathCell", "NSSegmentedCell", "NSSliderCell", "NSStepperCell",
                                 "NSTextFieldCell"),
        SUBCLASSES(NSCatalogColor, "NSDynamicNamedColor"),
        SUBCLASSES(NSControl, "NSBrowser", "NSButton", "NSComboButton", "NSDatePicker", "NSImageView",
                              "NSLevelIndicator", "NSMatrix", "NSPathControl", "NSScroller", "NSSegmentedControl",
                              "NSSlider", "NSStepper", "NSSwitch", "NSTextField"),
        SUBCLASSES(NSObjectController, "NSArrayController", "NSTreeController"),
        SUBCLASSES(NSPanel, "NSColorPanel", "NSFontPanel", "NSSavePanel"),
        SUBCLASSES(NSText, "NSTextView"),
        SUBCLASSES(NSTextAttachmentCell, "NSTokenAttachmentCell"),
        SUBCLASSES(NSTrackingSeparatorToolbarItem, "NSSeparatorToolbarItem"),
        SUBCLASSES(NSArrayController, "NSDictionaryController"),
        SUBCLASSES(NSButton, "NSPopUpButton"),
        SUBCLASSES(NSButtonCell, "NSMenuItemCell"),
        SUBCLASSES(NSMatrix, "NSForm"),
        SUBCLASSES(NSSavePanel, "NSOpenPanel"),
        SUBCLASSES(NSSliderCell, "NSColorScaleSliderCell"),
        SUBCLASSES(NSTableView, "NSOutlineView"),
        SUBCLASSES(NSTextField, "NSComboBox", "NSSearchField", "NSSecureTextField", "NSTokenField"),
        SUBCLASSES(NSTextFieldCell, "NSComboBoxCell", "NSSearchFieldCell", "NSSecureTextFieldCell",
                                    "NSTableHeaderCell", "NSTokenFieldCell"),
        SUBCLASSES(NSMenuItemCell, "NSPopUpButtonCell"),
        {}
    }},
    {"/System/Library/Frameworks/AddressBook.framework/AddressBook", (const class_group[]){
        SUBCLASSES(NSView, "ABPeoplePickerView", "ABPersonView"),
        {}
    }},
    {"/System/Library/Frameworks/Automator.framework/Automator", (const class_group[]){
        SUBCLASSES(NSController, "AMWorkflowController"),
        SUBCLASSES(NSView, "AMWorkflowView"),
        SUBCLASSES(NSBox, "AMGroupBox"),
        SUBCLASSES(NSPopUpButton, "AMPopUpButton", "_AMVariablePopUpButton"),
        SUBCLASSES(NSTokenField, "AMTokenField"),
        SUBCLASSES(NSTokenFieldCell, "AMTokenFieldCell"),
        SUBCLASSES(NSPopUpButtonCell, "_AMVariablePopUpButtonCell"),
        SUBCLASSES(_AMVariablePopUpButton, "AMPathPopUpButton"),
        {}
    }},
    {"/System/Library/Frameworks/DiscRecording.framework/DiscRecording", (const class_group[]){
        SUBCLASSES(NSFormatter, "DRMSFFormatter"),
        SUBCLASSES(NSNumber, "DRMSF"),
        {}
    }},
    {"/System/Library/Frameworks/Quartz.framework/Frameworks/ImageKit.framework/ImageKit", (const class_group[]){
        CLASSES("IKImageBrowserView", "IKImageView", "IKScannerDeviceView"),
        SUBCLASSES(NSObject, "IKInterfaceBuilderSharedDatasource", "IKInterfaceBuilderSharedDelegate"),
        SUBCLASSES(NSView, "IKCameraDeviceView", "IKDeviceBrowserView"),
        {}
    }},
    {"/System/Library/Frameworks/OSAKit.framework/OSAKit", (const class_group[]){
        SUBCLASSES(NSController, "OSADictionaryController", "OSAScriptController"),
        SUBCLASSES(NSSplitView, "OSASplitView"),
        SUBCLASSES(NSTextFieldCell, "OSAImageTextCell"),
        SUBCLASSES(NSTextView, "OSAScriptView"),
        SUBCLASSES(OSASplitView, "OSADictionaryView"),
        {}
    }},
    {"/System/Library/Frameworks/Quartz.framework/Frameworks/QuartzComposer.framework/QuartzComposer", (const class_group[]){
        SUBCLASSES(NSObject, "GFNode"),
        SUBCLASSES(GFNode, "GFGraph"),
        SUBCLASSES(NSController, "QCPatchController"),
        SUBCLASSES(NSView, "GFGraphBrowserView", "GFGraphEditorView", "QCCompositionParameterView",
                           "QCCompositionPickerView", "QCPatchParametersView", "QCView"),
        SUBCLASSES(GFGraph, "QCPatch"),
        SUBCLASSES(GFGraphBrowserView, "QCPatchBrowserView"),
        SUBCLASSES(GFGraphEditorView, "QCPatchEditorView"),
        {}
    }},
    {"/System/Library/Frameworks/SecurityInterface.framework/SecurityInterface", (const class_group[]){
        SUBCLASSES(NSObject, "SFIconCache"),
        SUBCLASSES(NSButton, "SFAnimatedLockButton"),
        {}
    }},
};

static void register_classes(void) {
    darwin_host_library_open("/System/Library/Frameworks/UIKit.framework/UIKit");
    for (size_t i = 0; i < sizeof(frameworks) / sizeof(frameworks[0]); i++) {
        for (const class_group *group = frameworks[i].groups; group->names; group++) {
            if (!group->parent) {
                continue;
            }
            Class parent = objc_lookUpClass(group->parent);
            if (!parent) {
                continue;
            }
            for (const char *const *name = group->names; *name; name++) {
                if (objc_lookUpClass(*name)) {
                    continue;
                }
                Class cls = objc_allocateClassPair(parent, *name, 0);
                if (cls) {
                    objc_registerClassPair(cls);
                }
            }
        }
    }
    darwin_appkit_color_init();
}

Class darwin_appkit_class(const char *library, const char *name) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    for (size_t i = 0; i < sizeof(frameworks) / sizeof(frameworks[0]); i++) {
        if (strcmp(frameworks[i].path, library) != 0) {
            continue;
        }
        for (const class_group *group = frameworks[i].groups; group->names; group++) {
            for (const char *const *entry = group->names; *entry; entry++) {
                if (strcmp(*entry, name) == 0) {
                    pthread_once(&once, register_classes);
                    return objc_lookUpClass(name);
                }
            }
        }
        break;
    }
    return Nil;
}
#endif
