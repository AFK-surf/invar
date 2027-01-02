import { abilityAccessCtrl, bundleManager, common, Permissions } from '@kit.AbilityKit';
import { accessibility } from '@kit.AccessibilityKit';
import { window } from '@kit.ArkUI';
import invar from 'libinvar_app.so';

const permissions: Permissions[] = ['ohos.permission.MICROPHONE', 'ohos.permission.CAMERA'];

interface PermissionChange {
  permission_changed: number;
}

export class SystemBridge {
  private win?: window.Window;
  private hidden?: boolean;
  private keyboard = (px: number): void => { invar.keyboardHeight(px); };
  private reader = (on: boolean): void => { invar.screenReader(on); };

  attach(win: window.Window): void {
    this.win = win;
    try {
      win.on('keyboardHeightChange', this.keyboard);
      this.keyboard(win.getWindowAvoidArea(window.AvoidAreaType.TYPE_KEYBOARD).bottomRect.height);
    } catch {}
    try {
      if (canIUse('SystemCapability.BarrierFree.Accessibility.Core')) {
        accessibility.on('screenReaderStateChange', this.reader);
      }
    } catch {}
    this.refresh();
    this.applyBars();
  }

  detach(): void {
    try {
      this.win?.off('keyboardHeightChange', this.keyboard);
    } catch {}
    try {
      if (canIUse('SystemCapability.BarrierFree.Accessibility.Core')) {
        accessibility.off('screenReaderStateChange', this.reader);
      }
    } catch {}
    this.win = undefined;
    this.keyboard(0);
  }

  private applyBars(): void {
    if (!this.win || this.hidden === undefined) return;
    try {
      if (canIUse('SystemCapability.WindowManager.WindowManager.Core')) {
        this.win.setWindowSystemBarEnable(this.hidden ? [] : ['status', 'navigation']).catch(() => {});
      }
    } catch {}
  }

  refresh(): void {
    try {
      if (canIUse('SystemCapability.BarrierFree.Accessibility.Vision')) {
        this.reader(accessibility.isScreenReaderOpenSync());
      }
    } catch {}
    // Only permissions the embedding application opted into are supported.
    const states: number[] = [0, 0];
    try {
      const info = bundleManager.getBundleInfoForSelfSync(bundleManager.BundleFlag.GET_BUNDLE_INFO_WITH_APPLICATION |
        bundleManager.BundleFlag.GET_BUNDLE_INFO_WITH_REQUESTED_PERMISSION);
      const manager = abilityAccessCtrl.createAtManager();
      for (let i = 0; i < permissions.length; i++) {
        const name = permissions[i];
        if (info.reqPermissionDetails.some(item => item.name === name)) {
          const grant = manager.checkAccessTokenSync(info.appInfo.accessTokenId, name);
          // API 18 only distinguishes granted and denied, including before the first prompt.
          states[i] = grant === abilityAccessCtrl.GrantStatus.PERMISSION_GRANTED ? 4 : 2;
        }
      }
    } catch {}
    invar.permissionStates(states[0], states[1]);
  }

  private async request(context: common.UIAbilityContext, kind: number, settings: boolean): Promise<void> {
    if (kind !== 0 && kind !== 1) return;
    const perm = permissions[kind];
    try {
      const manager = abilityAccessCtrl.createAtManager();
      if (settings) {
        // The settings dialog is available for previously revoked permissions.
        await manager.requestPermissionOnSetting(context, [perm]);
      } else {
        const res = await manager.requestPermissionsFromUser(context, [perm]);
        if (res.authResults[0] !== 0 && res.dialogShownResults?.[0] === false) {
          await manager.requestPermissionOnSetting(context, [perm]);
        }
      }
    } catch {
      // A rejected prompt must not change the result of the next status check.
    } finally {
      this.refresh();
      const change: PermissionChange = { permission_changed: kind };
      invar.post('system', JSON.stringify(change));
    }
  }

  tell(context: common.UIAbilityContext, what: string, words: string): void {
    if (what === 'systemBars') {
      this.hidden = words === '1';
      this.applyBars();
    } else if (what === 'permission' || what === 'permissionSettings') {
      this.request(context, Number(words), what === 'permissionSettings');
    }
  }
}
