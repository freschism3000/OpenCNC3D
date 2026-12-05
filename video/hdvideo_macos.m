/* Optional macOS MP4 overrides decoded with the system codecs. */
#import <AVFoundation/AVFoundation.h>
#import <AppKit/AppKit.h>
#import <CoreVideo/CoreVideo.h>
#include "hdvideo_macos.h"
#include "../app/userdir.h"
#include <SDL.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Share the application preference directory; never write into the app bundle. */
static BOOL hdPrefer = NO;
static NSString *hdFolder = nil;
static BOOL hdMenuInitialized = NO;
static BOOL hdSettingsLoaded = NO;
static NSMenuItem *hdOriginalItem, *hdPreferredItem, *hdAvailabilityItem;
static NSButton *hdOriginalRadio, *hdPreferredRadio;
static NSString *hdConfigPath(void) {
    char *pref = SDL_GetPrefPath(OPENCNC3D_PREF_ORG, OPENCNC3D_PREF_APP);
    if (!pref) return nil;
    NSString *directory = [NSString stringWithUTF8String:pref];
    SDL_free(pref);
    return [directory stringByAppendingPathComponent:@"hd-videos.json"];
}
static void hdSave(void) {
    NSDictionary *settings = @{ @"prefer_hd": @(hdPrefer), @"directory": hdFolder ?: @"" };
    NSData *data = [NSJSONSerialization dataWithJSONObject:settings options:NSJSONWritingPrettyPrinted error:NULL];
    NSError *error = nil;
    NSString *path = hdConfigPath();
    if (!path || ![data writeToFile:path options:NSDataWritingAtomic error:&error])
        fprintf(stderr, "MOVIE|settings-error|%s\n", error.localizedDescription.UTF8String);
    fprintf(stderr, "MOVIE|preference|%s\n", hdPrefer ? "HD" : "original");
}
static void hdRefresh(void) {
    hdOriginalRadio.state = hdPrefer ? NSControlStateValueOff : NSControlStateValueOn;
    hdPreferredRadio.state = hdPrefer ? NSControlStateValueOn : NSControlStateValueOff;
    hdOriginalItem.state = hdPrefer ? NSControlStateValueOff : NSControlStateValueOn;
    hdPreferredItem.state = hdPrefer ? NSControlStateValueOn : NSControlStateValueOff;
    NSUInteger count = 0;
    for (NSString *name in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:hdFolder error:NULL])
        if ([name.pathExtension.lowercaseString isEqualToString:@"mp4"]) ++count;
    hdAvailabilityItem.title = [NSString stringWithFormat:@"%lu HD video files in folder", (unsigned long)count];
}
@interface HDVideoMenu : NSObject <NSMenuDelegate>
- (void)original:(id)sender;
- (void)prefer:(id)sender;
- (void)chooseFolder:(id)sender;
- (void)showFolder:(id)sender;
- (void)settings:(id)sender;
@end
@implementation HDVideoMenu
- (void)original:(id)sender { hdPrefer = NO; hdSave(); hdRefresh(); }
- (void)prefer:(id)sender { hdPrefer = YES; hdSave(); hdRefresh(); }
- (void)showFolder:(id)sender { [[NSWorkspace sharedWorkspace] openURL:[NSURL fileURLWithPath:hdFolder]]; }
- (void)chooseFolder:(id)sender {
    NSOpenPanel *panel = [NSOpenPanel openPanel];
    panel.canChooseFiles = NO; panel.canChooseDirectories = YES; panel.allowsMultipleSelection = NO;
    panel.message = @"Choose a folder containing HD videos (for example, GDI10.mp4).";
    panel.directoryURL = [NSURL fileURLWithPath:hdFolder];
    if ([panel runModal] == NSModalResponseOK) {
        [hdFolder release]; hdFolder = [panel.URL.path copy]; hdSave(); hdRefresh();
    }
}
- (void)settings:(id)sender {
    hdRefresh();
    NSAlert *alert = [[[NSAlert alloc] init] autorelease];
    alert.messageText = @"Video quality";
    alert.informativeText = @"Choose the video quality for intros, briefings and cinematics. Changes are saved and apply to the next video.";
    [alert addButtonWithTitle:@"Done"];
    NSView *view = [[[NSView alloc] initWithFrame:NSMakeRect(0,0,440,164)] autorelease];
    hdOriginalRadio = [[[NSButton alloc] initWithFrame:NSMakeRect(0,124,430,28)] autorelease];
    hdOriginalRadio.buttonType = NSButtonTypeRadio; hdOriginalRadio.title = @"Original videos (VQA)";
    hdOriginalRadio.target = self; hdOriginalRadio.action = @selector(original:); [view addSubview:hdOriginalRadio];
    hdPreferredRadio = [[[NSButton alloc] initWithFrame:NSMakeRect(0,88,430,28)] autorelease];
    hdPreferredRadio.buttonType = NSButtonTypeRadio; hdPreferredRadio.title = @"Prefer HD videos";
    hdPreferredRadio.target = self; hdPreferredRadio.action = @selector(prefer:); [view addSubview:hdPreferredRadio];
    NSTextField *available = [NSTextField labelWithString:hdAvailabilityItem.title];
    available.frame = NSMakeRect(3,54,430,22); available.font = [NSFont boldSystemFontOfSize:13]; [view addSubview:available];
    NSTextField *fallback = [NSTextField wrappingLabelWithString:@"Missing HD videos automatically play in original quality. Matching MP4 files are detected when a video starts."];
    fallback.frame = NSMakeRect(3,2,430,44); fallback.textColor = [NSColor secondaryLabelColor]; [view addSubview:fallback];
    alert.accessoryView = view; hdRefresh();
    [alert runModal];
    hdOriginalRadio = nil; hdPreferredRadio = nil;
}
- (void)menuWillOpen:(NSMenu *)menu { hdRefresh(); }
@end
static HDVideoMenu *hdMenuController;
static void hdInitMenu(void) {
    if (hdMenuInitialized) return;
    if (!hdSettingsLoaded) {
        hdSettingsLoaded = YES;
        NSString *config = hdConfigPath();
        NSData *data = config ? [NSData dataWithContentsOfFile:config] : nil;
        id settings = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:NULL] : nil;
        if ([settings isKindOfClass:[NSDictionary class]]) {
            id prefer = settings[@"prefer_hd"], folder = settings[@"directory"];
            if ([prefer respondsToSelector:@selector(boolValue)]) hdPrefer = [prefer boolValue];
            if ([folder isKindOfClass:[NSString class]] && [folder length]) hdFolder = [folder copy];
        }
        if (!hdFolder) hdFolder = [[[[NSFileManager defaultManager] currentDirectoryPath]
            stringByAppendingPathComponent:@"dosdata/movies"] copy];
    }
    /* Decoder-only command line tests do not create or own a desktop application. */
    if (!NSApp || !NSApp.mainMenu) return;
    hdMenuInitialized = YES;
    hdMenuController = [[HDVideoMenu alloc] init];
    NSMenu *menu = [[[NSMenu alloc] initWithTitle:@"Videos"] autorelease];
    menu.autoenablesItems = NO; menu.delegate = hdMenuController;
    hdOriginalItem = [menu addItemWithTitle:@"Original videos (VQA)" action:@selector(original:) keyEquivalent:@""];
    hdPreferredItem = [menu addItemWithTitle:@"Prefer HD videos" action:@selector(prefer:) keyEquivalent:@""];
    hdOriginalItem.target = hdMenuController; hdPreferredItem.target = hdMenuController;
    [menu addItem:[NSMenuItem separatorItem]];
    NSMenuItem *settingsItem = [menu addItemWithTitle:@"Video settings…" action:@selector(settings:) keyEquivalent:@""];
    settingsItem.target = hdMenuController;
    hdAvailabilityItem = [menu addItemWithTitle:@"" action:NULL keyEquivalent:@""]; hdAvailabilityItem.enabled = NO;
    NSMenuItem *note = [menu addItemWithTitle:@"Missing HD videos: use original" action:NULL keyEquivalent:@""]; note.enabled = NO;
    note = [menu addItemWithTitle:@"Changes apply to the next video" action:NULL keyEquivalent:@""]; note.enabled = NO;
    [menu addItem:[NSMenuItem separatorItem]];
    NSMenuItem *item = [menu addItemWithTitle:@"Show HD folder in Finder" action:@selector(showFolder:) keyEquivalent:@""]; item.target = hdMenuController;
    item = [menu addItemWithTitle:@"Choose HD folder…" action:@selector(chooseFolder:) keyEquivalent:@""]; item.target = hdMenuController;
    NSMenuItem *root = [[[NSMenuItem alloc] initWithTitle:@"Videos" action:NULL keyEquivalent:@""] autorelease];
    root.submenu = menu; [NSApp.mainMenu addItem:root]; hdRefresh();
}
int hdvideo_prefer_hd(void) { hdInitMenu(); return hdPrefer ? 1 : 0; }
void hdvideo_set_prefer_hd(int enabled) { hdInitMenu(); hdPrefer = enabled != 0; hdSave(); hdRefresh(); }
int hdvideo_available_count(void) {
    hdInitMenu(); int count = 0;
    for (NSString *name in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:hdFolder error:NULL])
        if ([name.pathExtension.lowercaseString isEqualToString:@"mp4"]) ++count;
    return count;
}
int hdvideo_override_path(const char *vqa, char *path, int capacity) {
    if (!vqa || !path || capacity <= 0) return 0;
    @autoreleasepool {
        hdInitMenu();
        if (!hdPrefer) return 0;
        NSString *input = [NSString stringWithUTF8String:vqa];
        NSString *name = [[input.lastPathComponent stringByDeletingPathExtension] stringByAppendingPathExtension:@"mp4"];
        NSArray *candidates = @[[hdFolder stringByAppendingPathComponent:name],
            [[input stringByDeletingPathExtension] stringByAppendingPathExtension:@"mp4"]];
        for (NSString *candidate in candidates) {
            if ([[NSFileManager defaultManager] isReadableFileAtPath:candidate]) {
                const char *utf8 = candidate.fileSystemRepresentation;
                if (strlen(utf8) >= (size_t)capacity) continue;
                strcpy(path, utf8); return 1;
            }
        }
        return 0;
    }
}

@interface HDVideoState : NSObject {
@public
    AVAssetReader *videoReader, *audioReader;
    AVAssetReaderTrackOutput *videoOutput, *audioOutput;
    NSMutableData *pcm;
    unsigned char *pixels;
    int width, height, frames, fps, decoded;
    long long audioSamples;
}
@end
@implementation HDVideoState
- (void)dealloc {
    [videoReader cancelReading]; [audioReader cancelReading];
    [videoOutput release]; [audioOutput release];
    [videoReader release]; [audioReader release];
    [pcm release]; free(pixels); [super dealloc];
}
@end

HDVideo *hdvideo_open(const char *path, char *error, int capacity) {
    @autoreleasepool {
        HDVideoState *s = [[HDVideoState alloc] init];
        NSError *failure = nil;
        AVURLAsset *asset = [AVURLAsset URLAssetWithURL:
            [NSURL fileURLWithPath:[NSString stringWithUTF8String:path]] options:nil];
        AVAssetTrack *track = [[asset tracksWithMediaType:AVMediaTypeVideo] firstObject];
        double rate = track.nominalFrameRate;
        double duration = CMTimeGetSeconds(track.timeRange.duration);
        s->width = (int)track.naturalSize.width;
        s->height = (int)track.naturalSize.height;
        s->fps = (int)llround(rate);
        /* This adapter preserves the integer-rate, unrotated C&C movie contract. */
        if (!track || !isfinite(duration) || duration <= 0 || duration > 3600 ||
            s->width < 1 || s->height < 1 || s->width > 4096 || s->height > 4096 ||
            s->fps < 1 || s->fps > 60 || fabs(rate - s->fps) > 0.001 ||
            !CGAffineTransformIsIdentity(track.preferredTransform)) {
            snprintf(error, capacity, "unsupported MP4 dimensions, rate or transform");
            [s release]; return NULL;
        }
        s->frames = (int)llround(duration * s->fps);
        s->pixels = malloc((size_t)s->width * s->height * 4);
        s->pcm = [[NSMutableData alloc] init];
        s->videoReader = [[AVAssetReader alloc] initWithAsset:asset error:&failure];
        s->videoOutput = [[AVAssetReaderTrackOutput alloc] initWithTrack:track outputSettings:
            @{(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA)}];
        s->videoOutput.alwaysCopiesSampleData = NO;
        if (!s->pixels || !s->videoReader || ![s->videoReader canAddOutput:s->videoOutput]) goto fail;
        [s->videoReader addOutput:s->videoOutput];
        if (![s->videoReader startReading]) goto fail;

        track = [[asset tracksWithMediaType:AVMediaTypeAudio] firstObject];
        if (track) {
            s->audioReader = [[AVAssetReader alloc] initWithAsset:asset error:&failure];
            s->audioOutput = [[AVAssetReaderTrackOutput alloc] initWithTrack:track outputSettings:@{
                AVFormatIDKey: @(kAudioFormatLinearPCM), AVSampleRateKey: @22050,
                AVNumberOfChannelsKey: @1, AVLinearPCMBitDepthKey: @16,
                AVLinearPCMIsFloatKey: @NO, AVLinearPCMIsBigEndianKey: @NO,
                AVLinearPCMIsNonInterleaved: @NO}];
            if (!s->audioReader || ![s->audioReader canAddOutput:s->audioOutput]) goto fail;
            [s->audioReader addOutput:s->audioOutput];
            if (![s->audioReader startReading]) goto fail;
        }
        return (HDVideo *)s;
    fail:
        snprintf(error, capacity, "%s", [[failure ?: s->videoReader.error ?: s->audioReader.error
            localizedDescription] UTF8String] ?: "native decoder failed");
        [s release]; return NULL;
    }
}

void hdvideo_close(HDVideo *v) { [(HDVideoState *)v release]; }
int hdvideo_width(HDVideo *v) { return ((HDVideoState *)v)->width; }
int hdvideo_height(HDVideo *v) { return ((HDVideoState *)v)->height; }
int hdvideo_frames(HDVideo *v) { return ((HDVideoState *)v)->frames; }
int hdvideo_fps(HDVideo *v) { return ((HDVideoState *)v)->fps; }
const unsigned char *hdvideo_pixels(HDVideo *v) { return ((HDVideoState *)v)->pixels; }
int hdvideo_audio_pending(HDVideo *v) { return (int)[((HDVideoState *)v)->pcm length]; }
int hdvideo_take_audio(HDVideo *v, void *dst, int capacity) {
    HDVideoState *s = (HDVideoState *)v;
    int count = (int)[s->pcm length];
    if (count > capacity) count = capacity;
    if (count <= 0) return 0;
    memcpy(dst, [s->pcm bytes], count);
    [s->pcm replaceBytesInRange:NSMakeRange(0, count) withBytes:NULL length:0];
    return count;
}

int hdvideo_next(HDVideo *v) {
    @autoreleasepool {
        HDVideoState *s = (HDVideoState *)v;
        CMSampleBufferRef sample = [s->videoOutput copyNextSampleBuffer];
        if (!sample) return s->videoReader.status == AVAssetReaderStatusFailed ? -1 : 0;
        CVPixelBufferRef image = CMSampleBufferGetImageBuffer(sample);
        if (!image || CVPixelBufferGetWidth(image) != (size_t)s->width ||
            CVPixelBufferGetHeight(image) != (size_t)s->height ||
            CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
            CFRelease(sample); return -1;
        }
        const unsigned char *base = CVPixelBufferGetBaseAddress(image);
        size_t stride = CVPixelBufferGetBytesPerRow(image);
        for (int y = 0; y < s->height; ++y) {
            const unsigned char *src = base + y * stride;
            unsigned char *dst = s->pixels + (size_t)y * s->width * 4;
            for (int x = 0; x < s->width; ++x) {
                dst[4*x] = src[4*x+2]; dst[4*x+1] = src[4*x+1];
                dst[4*x+2] = src[4*x]; dst[4*x+3] = 255;
            }
        }
        CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
        CFRelease(sample);
        ++s->decoded;
        /* Feed the existing small movie ring incrementally, retaining the final audio tail. */
        double until = (double)s->decoded / s->fps + 0.05;
        if (s->decoded >= s->frames) until += 1.0;
        while (s->audioOutput && s->audioSamples < (long long)(until * 22050)) {
            sample = [s->audioOutput copyNextSampleBuffer];
            if (!sample) {
                if (s->audioReader.status == AVAssetReaderStatusFailed) return -1;
                break;
            }
            CMBlockBufferRef buffer = CMSampleBufferGetDataBuffer(sample);
            size_t count = buffer ? CMBlockBufferGetDataLength(buffer) : 0;
            if (count > 1024 * 1024 || [s->pcm length] + count > 4 * 1024 * 1024) {
                CFRelease(sample); return -1;
            }
            size_t offset = [s->pcm length];
            [s->pcm increaseLengthBy:count];
            OSStatus result = CMBlockBufferCopyDataBytes(buffer, 0, count,
                (unsigned char *)[s->pcm mutableBytes] + offset);
            s->audioSamples += count / 2;
            CFRelease(sample);
            if (result != noErr) return -1;
        }
        return 1;
    }
}
