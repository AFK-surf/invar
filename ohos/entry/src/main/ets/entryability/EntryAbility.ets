import { AbilityConstant, bundleManager, Configuration, ConfigurationConstant, UIAbility, Want } from '@kit.AbilityKit';
import { display, KeyboardAvoidMode, window } from '@kit.ArkUI';
import { i18n } from '@kit.LocalizationKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { haptic, Hardware } from './Hardware';
import { Bridge } from './Bridge';
import invar from 'libinvar_app.so';
import { SystemBridge } from './SystemBridge';

const SHOWN = 1;
const IN_FRONT = 2;

function clamp(v: number, lo: number, hi: number): number {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

function topInset(rect: window.Rect, winH: number): number {
  if (rect.width <= 0 || rect.height <= 0 || winH <= 0) return 0;
  if (rect.top >= winH || rect.top + rect.height <= 0) return 0;
  return clamp(rect.top + rect.height, 0, winH);
}

function bottomInset(rect: window.Rect, winH: number): number {
  if (rect.width <= 0 || rect.height <= 0 || winH <= 0) return 0;
  if (rect.top >= winH || rect.top + rect.height <= 0) return 0;
  return clamp(winH - rect.top, 0, winH);
}

function leftInset(rect: window.Rect, winW: number): number {
  if (rect.width <= 0 || rect.height <= 0 || winW <= 0) return 0;
  if (rect.left >= winW || rect.left + rect.width <= 0) return 0;
  return clamp(rect.left + rect.width, 0, winW);
}

function rightInset(rect: window.Rect, winW: number): number {
  if (rect.width <= 0 || rect.height <= 0 || winW <= 0) return 0;
  if (rect.left >= winW || rect.left + rect.width <= 0) return 0;
  return clamp(winW - rect.left, 0, winW);
}

export default class EntryAbility extends UIAbility {
  private hardware: Hardware = new Hardware();
  private bridge: Bridge = new Bridge();
  private systemBridge = new SystemBridge();
  private main?: window.Window;
  private density: number = 1;
  private refreshRate: number = 0;
  private watched?: window.Window;
  private onDisplayChange?: () => void;
  private lastBars: string = '';
  private fullScreen: boolean = false;

  onCreate(want: Want, launchParam: AbilityConstant.LaunchParam): void {
    let version = '0.0.0';
    try {
      version = bundleManager.getBundleInfoForSelfSync(bundleManager.BundleFlag.GET_BUNDLE_INFO_DEFAULT).versionName;
    } catch (err) {
      hilog.warn(0x1A7A, 'invar', 'version lookup failed: %{public}s', String(err));
    }
    let languages = 'en-US';
    try {
      languages = i18n.System.getPreferredLanguageList().join(',');
    } catch (err) {
      hilog.warn(0x1A7A, 'invar', 'language lookup failed: %{public}s', String(err));
    }
    this.bridge.install(this.context);
    invar.start(this.context.filesDir, this.context.cacheDir, languages, version,
      (what: string, words: string) => this.tell(what, words));
    this.hardware.init();
    // (the system's dark look followed, and told as it changes)
    try {
      this.context.getApplicationContext().setColorMode(ConfigurationConstant.ColorMode.COLOR_MODE_NOT_SET);
    } catch (err) {
      hilog.warn(0x1A7A, 'invar', 'setColorMode failed: %{public}s', String(err));
    }
    this.device(this.context.config);
  }

  onConfigurationUpdate(config: Configuration): void {
    this.device(config);
    this.hardware.windowChanged(this.main);
  }

  onWindowStageCreate(stage: window.WindowStage): void {
    try {
      stage.on('windowStageEvent', (event) => {
        if (event === window.WindowStageEventType.ACTIVE) {
          this.systemBridge.refresh();
          invar.state(SHOWN | IN_FRONT);
          this.reportBars();
        } else if (event === window.WindowStageEventType.INACTIVE) {
          invar.state(SHOWN);
        }
      });
    } catch (err) {
      hilog.warn(0x1A7A, 'invar', 'windowStageEvent listener failed: %{public}s', String(err));
    }
    stage.loadContent('pages/Index', (err) => {
      if (err.code) {
        hilog.error(0x1A7A, 'invar', 'the page was not loaded: %{public}s', err.message);
        return;
      }
      try {
        const win = stage.getMainWindowSync();
        this.main = win;
        this.hardware.windowChanged(win);
        this.bridge.windowChanged(win);
        this.systemBridge.attach(win);
        this.fullScreen = false;
        this.lastBars = '';
        // (the page made shorter by the keyboard, not pushed up under the status bar)
        win.getUIContext().setKeyboardAvoidMode(KeyboardAvoidMode.RESIZE);
        // Edge-to-edge under the system bars, with safe-area insets reported on the `system` channel (`bars`).
        // Only hide the system title bar / window buttons when not in freeform/split/maximized desktop mode.
        if (canIUse('SystemCapability.Window.SessionManager')) {
          hilog.info(0x1A7A, 'invar', 'window SessionManager=true');
          try {
            win.on('windowStatusChange', () => this.hardware.windowChanged(win));
          } catch (err) {
            // A phone without window modes need not offer this listener.
          }
          let status: window.WindowStatusType = window.WindowStatusType.UNDEFINED;
          try {
            status = win.getWindowStatus();
            hilog.info(0x1A7A, 'invar', 'windowStatus=%{public}d', status);
          } catch (statusErr) {
            hilog.warn(0x1A7A, 'invar', 'getWindowStatus failed: %{public}s', String(statusErr));
          }
          const isWindowed = status === window.WindowStatusType.FLOATING ||
            status === window.WindowStatusType.SPLIT_SCREEN ||
            status === window.WindowStatusType.MAXIMIZE;
          if (!isWindowed) {
            try {
              win.setWindowDecorVisible(false);
              hilog.info(0x1A7A, 'invar', 'setWindowDecorVisible(false) ok');
            } catch (decorErr) {
              hilog.warn(0x1A7A, 'invar', 'setWindowDecorVisible failed: %{public}s', String(decorErr));
            }
            try {
              win.setWindowTitleButtonVisible(false, false, false);
              hilog.info(0x1A7A, 'invar', 'setWindowTitleButtonVisible(false, false, false) ok');
            } catch (btnErr) {
              hilog.warn(0x1A7A, 'invar', 'setWindowTitleButtonVisible failed: %{public}s', String(btnErr));
            }
          }
        } else {
          hilog.info(0x1A7A, 'invar', 'window SessionManager=false');
        }
        win.setWindowLayoutFullScreen(true).then(() => {
          if (this.main !== win) return;
          this.fullScreen = true;
          this.reportBars();
        }).catch((fsErr: Error) => {
          if (this.main !== win) return;
          this.fullScreen = false;
          this.reportBars();
          hilog.warn(0x1A7A, 'invar', 'setWindowLayoutFullScreen failed: %{public}s', String(fsErr));
        });
        try {
          win.on('avoidAreaChange', () => {
            this.reportBars();
          });
        } catch (avoidErr) {
          hilog.warn(0x1A7A, 'invar', 'avoidAreaChange listener failed: %{public}s', String(avoidErr));
        }
      } catch (winErr) {
        hilog.error(0x1A7A, 'invar', 'window setup failed: %{public}s', String(winErr));
      }
    });
  }

  onWindowStageDestroy(): void {
    this.unwatchWindow();
    try {
      this.main?.off('avoidAreaChange');
    } catch (err) {
      hilog.warn(0x1A7A, 'invar', 'avoidAreaChange off failed: %{public}s', String(err));
    }
    if (canIUse('SystemCapability.Window.SessionManager')) {
      try {
        this.main?.off('windowStatusChange');
      } catch (err) {
        // Not registered on all devices.
      }
    }
    this.bridge.windowChanged(undefined);
    this.systemBridge.detach();
    this.main = undefined;
    this.hardware.windowChanged(undefined);
    this.lastBars = '';
    this.fullScreen = false;
  }

  onDestroy(): void {
    this.hardware.destroy();
  }

  onForeground(): void {
    this.hardware.show(true);
    invar.state(SHOWN);
  }

  onBackground(): void {
    this.hardware.show(false);
    invar.state(0);
  }

  private currentDisplay(): display.Display | undefined {
    const win = this.main;
    if (win) {
      try {
        const id = win.getWindowProperties().displayId;
        if (id !== undefined && id >= 0) return display.getDisplayByIdSync(id);
      } catch (err) {
        hilog.warn(0x1A7A, 'invar', 'window display lookup failed: %{public}s', String(err));
      }
    }
    try {
      return display.getDefaultDisplaySync();
    } catch (err) {
      hilog.warn(0x1A7A, 'invar', 'display lookup failed: %{public}s', String(err));
      return undefined;
    }
  }

  // XComponent supplies pixel sizes. A move to a different screen can
  // change the scale and the refresh rate without resizing the surface.
  private watchWindow(win: window.Window): void {
    if (this.watched === win) return;
    if (this.watched) this.unwatchWindow();
    this.watched = win;
    const changed = (): void => {
      if (this.main === win && this.onDisplayChange === changed) this.reportBars();
    };
    this.onDisplayChange = changed;
    try {
      display.on('change', changed);
    } catch (err) {
      hilog.warn(0x1A7A, 'invar', 'display change listener failed: %{public}s', String(err));
    }
    try {
      win.on('windowSizeChange', changed);
    } catch (err) {
      hilog.warn(0x1A7A, 'invar', 'windowSizeChange listener failed: %{public}s', String(err));
    }
    if (canIUse('SystemCapability.Window.SessionManager')) {
      try {
        win.on('displayIdChange', changed);
      } catch (err) {
        hilog.warn(0x1A7A, 'invar', 'displayIdChange listener failed: %{public}s', String(err));
      }
    }
  }

  private unwatchWindow(): void {
    const win = this.watched;
    const changed = this.onDisplayChange;
    this.watched = undefined;
    this.onDisplayChange = undefined;
    if (!win || !changed) return;
    try {
      display.off('change', changed);
    } catch (err) {
      hilog.warn(0x1A7A, 'invar', 'display change off failed: %{public}s', String(err));
    }
    try {
      win.off('windowSizeChange', changed);
    } catch (err) {
      hilog.warn(0x1A7A, 'invar', 'windowSizeChange off failed: %{public}s', String(err));
    }
    if (canIUse('SystemCapability.Window.SessionManager')) {
      try {
        win.off('displayIdChange', changed);
      } catch (err) {
        hilog.warn(0x1A7A, 'invar', 'displayIdChange off failed: %{public}s', String(err));
      }
    }
  }

  private device(config: Configuration): void {
    this.reportBars(config);
  }

  private reportBars(config?: Configuration): void {
    const win = this.main;
    if (win) this.watchWindow(win);
    const screen = this.currentDisplay();
    const d = screen && screen.densityPixels > 0 ? screen.densityPixels : this.density;
    const hz = screen?.refreshRate ?? 0;
    if (config || d !== this.density || hz !== this.refreshRate) {
      const settings = config ?? this.context.config;
      const dark = settings.colorMode === ConfigurationConstant.ColorMode.COLOR_MODE_DARK;
      this.density = d;
      this.refreshRate = hz;
      invar.device(d, dark, settings.fontSizeScale ?? 1, hz);
    }
    if (!win || !this.fullScreen) return;
    try {
      const rect = win.getWindowProperties().windowRect;
      const winW = rect.width;
      const winH = rect.height;
      if (winW <= 0 || winH <= 0) return;
      const sys = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_SYSTEM);
      const cut = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_CUTOUT);
      const nav = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_NAVIGATION_INDICATOR);
      const top = Math.max(
        topInset(sys.topRect, winH),
        topInset(cut.topRect, winH),
        topInset(nav.topRect, winH)
      ) / d;
      const bottom = Math.max(
        bottomInset(sys.bottomRect, winH),
        bottomInset(cut.bottomRect, winH),
        bottomInset(nav.bottomRect, winH)
      ) / d;
      const left = Math.max(
        leftInset(sys.leftRect, winW),
        leftInset(cut.leftRect, winW),
        leftInset(nav.leftRect, winW)
      ) / d;
      const right = Math.max(
        rightInset(sys.rightRect, winW),
        rightInset(cut.rightRect, winW),
        rightInset(nav.rightRect, winW)
      ) / d;
      const payload = `{"bars":{"top":${top.toFixed(2)},"bottom":${bottom.toFixed(2)},"left":${left.toFixed(2)},"right":${right.toFixed(2)}}}`;
      if (payload !== this.lastBars) {
        invar.post('system', payload);
        this.lastBars = payload;
        hilog.info(0x1A7A, 'invar', 'bars=%{public}s (win=%{public}dx%{public}d d=%{public}s)', payload, winW, winH, d.toFixed(2));
      }
    } catch (err) {
      hilog.warn(0x1A7A, 'invar', 'getWindowAvoidArea failed: %{public}s', String(err));
    }
  }

  private tell(what: string, words: string): void {
    this.systemBridge.tell(this.context, what, words);
    if (what === 'tilt') {
      this.hardware.tilt(Number(words));
    } else if (what === 'haptic') {
      haptic(Number(words));
    } else if (what === 'turnable') {
      this.hardware.setTurnable(this.main, words === '1');
    } else if (what === 'openUrl') {
      this.context.openLink(words).catch((err: Error) => {
        hilog.warn(0x1A7A, 'invar', 'not opened: %{public}s', err.message);
      });
    } else if (what === 'dark') {
      const color = words === '1' ? '#FFFFFF' : '#000000';
      this.main?.setWindowSystemBarProperties({
        statusBarContentColor: color,
        navigationBarContentColor: color,
      }).catch((err: Error) => {
        hilog.warn(0x1A7A, 'invar', 'setWindowSystemBarProperties failed: %{public}s', String(err));
      });
    } else if (what === 'menu') {
      AppStorage.setOrCreate('textMenu', words);
    } else if (what === 'exit') {
      this.context.terminateSelf().catch((err: Error) => {
        hilog.warn(0x1A7A, 'invar', 'terminateSelf failed: %{public}s', String(err));
      });
    }
  }
}
