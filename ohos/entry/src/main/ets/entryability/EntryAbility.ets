import { AbilityConstant, bundleManager, Configuration, ConfigurationConstant, UIAbility, Want } from '@kit.AbilityKit';
import { display, KeyboardAvoidMode, window } from '@kit.ArkUI';
import { i18n } from '@kit.LocalizationKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import invar from 'libinvar_app.so';

const SHOWN = 1;
const IN_FRONT = 2;

export default class EntryAbility extends UIAbility {
  private main?: window.Window;

  onCreate(want: Want, launchParam: AbilityConstant.LaunchParam): void {
    const version = bundleManager.getBundleInfoForSelfSync(bundleManager.BundleFlag.GET_BUNDLE_INFO_DEFAULT).versionName;
    invar.start(this.context.filesDir, this.context.cacheDir, i18n.System.getPreferredLanguageList().join(','), version,
      (what: string, words: string) => this.tell(what, words));
    // (the system's dark look followed, and told as it changes)
    this.context.getApplicationContext().setColorMode(ConfigurationConstant.ColorMode.COLOR_MODE_NOT_SET);
    this.device(this.context.config);
  }

  onConfigurationUpdate(config: Configuration): void {
    this.device(config);
  }

  onWindowStageCreate(stage: window.WindowStage): void {
    stage.on('windowStageEvent', (event) => {
      if (event === window.WindowStageEventType.ACTIVE) invar.state(SHOWN | IN_FRONT);
      else if (event === window.WindowStageEventType.INACTIVE) invar.state(SHOWN);
    });
    stage.loadContent('pages/Index', (err) => {
      if (err.code) {
        hilog.error(0x1A7A, 'invar', 'the page was not loaded: %{public}s', err.message);
        return;
      }
      this.main = stage.getMainWindowSync();
      // (the page made shorter by the keyboard, not pushed up under the status bar)
      this.main.getUIContext().setKeyboardAvoidMode(KeyboardAvoidMode.RESIZE);
    });
  }

  onWindowStageDestroy(): void {
    this.main = undefined;
  }

  onForeground(): void {
    invar.state(SHOWN);
  }

  onBackground(): void {
    invar.state(0);
  }

  private device(config: Configuration): void {
    const dark = config.colorMode === ConfigurationConstant.ColorMode.COLOR_MODE_DARK;
    invar.device(display.getDefaultDisplaySync().densityPixels, dark, config.fontSizeScale ?? 1);
  }

  private tell(what: string, words: string): void {
    if (what === 'openUrl') {
      this.context.openLink(words).catch((err: Error) => {
        hilog.warn(0x1A7A, 'invar', 'not opened: %{public}s', err.message);
      });
    } else if (what === 'dark') {
      this.main?.setWindowSystemBarProperties({ statusBarContentColor: words === '1' ? '#FFFFFF' : '#000000' });
    } else if (what === 'menu') {
      AppStorage.setOrCreate('textMenu', words);
    } else if (what === 'exit') {
      this.context.terminateSelf();
    }
  }
}
