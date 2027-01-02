// What packages/host/native/ohos_app.c gives the shell.

/** Once, before the page is loaded: the app's directories, the user's languages ("zh-Hans-CN,en-US"), its version, and
 * what the shell does for the app: `openUrl` (a URL), `dark` ("1": light words on the bars), `menu` (the text menu over
 * "x,y,w,h,offers,session,plain" in pixels, offers 1 cut, 2 copy, 4 paste, 8 select all; "": put away), `exit`,
 * `tilt` (generation, 0 to stop), `haptic` (kind 0-7), `turnable` (1 to follow rotation, 0 upright). */
export const start: (files: string, cache: string, languages: string, version: string,
  tell: (what: string, words: string) => void) => void;
/** As the app starts and as any changes: pixels a point, the system's dark look, its font scale and display rate in Hz. */
export const device: (density: number, dark: boolean, fontScale: number, refreshRate?: number) => void;
/** The app shown (1), also in front (3), or neither (0): @hostapi.set_app_state's. */
export const state: (n: number) => void;
/** The system's back: whether the app takes it. */
export const back: () => boolean;
/** Chosen in the text menu: 0 paste, 12 select all, 13 copy, 14 cut; `session` and `plain` as the menu was told with. */
export const menu: (what: number, session: number, plain: number) => void;
/** What the system says, for the app's handler of `channel`. */
export const post: (channel: string, json: string) => void;
/** Sensor availability, phone orientation policy and floating window radius in vp. */
export const hardware: (sensor: boolean, phone: boolean, radius: number) => void;
/** Rotation vector (state 2) or a subscription failure (3 denied, 4 unavailable, 5 error). */
export const tilt: (gen: number, state: number, x: number, y: number, z: number, w: number) => void;
/** Install once before start. The native reply token is a decimal uint64 string. */
export const bridge: (cache: string, downloads: string, files: string,
  send: (op: string, id: number, option: number, name: string, mime: string, path: string, text: string) => void) => void;
export const registerNative: (name: string, enabled: boolean) => void;
export const reply: (id: number, token: string, ok: boolean, payload: string) => void;
/** 1 accepted, 0 skipped, -1 already ended. */
export const picked: (id: number, name: string, fd: number, size: number, data: ArrayBuffer) => number;
export const pickDone: (id: number) => boolean;
export const kept: (id: number, state: number, where: string) => void;
/** A message with binary data. Both the JSON and the buffer are copied before return. */
export const postBytes: (channel: string, json: string, bytes: ArrayBuffer) => boolean;
/** Window keyboard height in physical pixels. */
export const keyboardHeight: (px: number) => void;
export const screenReader: (enabled: boolean) => void;
/** SystemPermission wire codes, 0 when undeclared. */
export const permissionStates: (microphone: number, camera: number) => void;
