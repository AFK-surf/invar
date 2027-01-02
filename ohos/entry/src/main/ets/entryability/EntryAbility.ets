import { AbilityConstant, bundleManager, Configuration, ConfigurationConstant, UIAbility, Want } from '@kit.AbilityKit';
import { display, KeyboardAvoidMode, window } from '@kit.ArkUI';
import { i18n } from '@kit.LocalizationKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { haptic, Hardware } from './Hardware';
import invar from 'libinvar_app.so';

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
  private main?: window.Window;
  private density: number = 1;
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
          this.fullScreen = true;
          this.reportBars();
        }).catch((fsErr: Error) => {
          this.fullScreen = false;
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

  private currentDensity(): number {
    const win = this.main;
    if (win) {
      try {
        const displayId = win.getWindowProperties().displayId;
        if (displayId !== undefined && displayId >= 0) {
          const d = display.getDisplayByIdSync(displayId).densityPixels;
          if (d > 0) return d;
        }
      } catch (err) {
        hilog.warn(0x1A7A, 'invar', 'window display lookup failed: %{public}s', String(err));
      }
    }
    try {
      const d = display.getDefaultDisplaySync().densityPixels;
      if (d > 0) return d;
    } catch (err) {
      hilog.warn(0x1A7A, 'invar', 'display lookup failed: %{public}s', String(err));
    }
    return this.density > 0 ? this.density : 1;
  }

  private device(config: Configuration): void {
    const dark = config.colorMode === ConfigurationConstant.ColorMode.COLOR_MODE_DARK;
    this.density = this.currentDensity();
    invar.device(this.density, dark, config.fontSizeScale ?? 1);
    this.reportBars();
  }

  private reportBars(): void {
    const win = this.main;
    if (!win || !this.fullScreen) return;
    try {
      const rect = win.getWindowProperties().windowRect;
      const winW = rect.width;
      const winH = rect.height;
      if (winW <= 0 || winH <= 0) return;
      const sys = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_SYSTEM);
      const cut = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_CUTOUT);
      const nav = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_NAVIGATION_INDICATOR);
      const d = this.currentDensity();
      this.density = d;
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
