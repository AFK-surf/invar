# On iOS an app asks for the microphone, the camera and the photo library

The App Store turns down an app whose code names any of the three and whose `Info.plist` does not say what for
(`ITMS-90683: Missing purpose string in Info.plist`). Every iOS app had all three in it from the host, used or not. Now
each is built in only where the app asks for it. Nothing changes on macOS and the other platforms.

An app that uses none of them has nothing to do, and needs none of the keys below for the App Store. One that does asks
for those it uses, in the `pion.toml` of the app itself:

```toml
# before: nothing to say

# after
[link.dep.host.ios]
cc_flags = ["-DINVAR_IOS_MIC=1", "-DINVAR_IOS_CAMERA=1", "-DINVAR_IOS_PHOTOS=1"]
```

| Flag | What needs it | Without it | Its keys in `Info.plist` |
|---|---|---|---|
| `INVAR_IOS_MIC` | `MicStream`; `SystemPermission::Microphone` | `MicState::Unavailable`; `PermissionStatus::Unsupported` | `NSMicrophoneUsageDescription` |
| `INVAR_IOS_CAMERA` | `NativeView::camera`; `PickKind::Camera`; `SystemPermission::Camera` | `CameraState::Unsupported`; no pick (`None`); `PermissionStatus::Unsupported` | `NSCameraUsageDescription` |
| `INVAR_IOS_PHOTOS` | `gallery_access` and the rest of the gallery, `pick_photo`; `KeepWay::Photos` | `GalleryAccess::NoGallery`, `None`; the Files sheet asks where to keep it | `NSPhotoLibraryUsageDescription`; `NSPhotoLibraryAddUsageDescription` |

An app that uses one it did not ask for finds a line in its log, once for each flag: `invar: built without INVAR_IOS_MIC
(docs/upgrade/ios-privacy.md)`.

- **Nothing to ask for**: photos and files a person picks (`PickKind::Photos`, `PickKind::Files`). The system's pickers
  show them, and the app gets only those.
- **Several files kept at once** are asked about one after another, each `Keeping` until its turn. Until now only the
  first was, and the others stayed `Keeping`.
- **Web pages, and the system's share sheet**, use them through the system (a page's camera, a picture saved): no flag,
  but the keys, as before.
- **A build of its own** (Xcode, a script) gives the same flags to every source of the host. `INVAR_IOS_PHOTOS` links
  `Photos` by itself.
- **A microphone kept from the app by a restriction** (Screen Time, a profile) is `PermissionStatus::Denied` on iOS now,
  no longer `Restricted`: the audio session, which is asked, does not tell the two apart.

## Check it

In an app that asks for none of them, neither prints anything:

```sh
otool -L MyApp.app/MyApp | grep Photos.framework
{ nm -u MyApp.app/MyApp; strings -a MyApp.app/MyApp; } | grep -E \
  -e '[rR]ecordPermission|CategoryRecord|PlayAndRecord|inputNode|AVAudioRecorder' \
  -e 'AVCapture|AVMediaType|UIImagePicker|PHPhotoLibrary|PHAsset|PHImageManager'
```

What still prints is named by the app's own code or another library's.
