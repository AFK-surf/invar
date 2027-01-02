import { window } from '@kit.ArkUI';
import { BusinessError, deviceInfo } from '@kit.BasicServicesKit';
import { sensor, vibrator } from '@kit.SensorServiceKit';
import invar from 'libinvar_app.so';

// Medium, rigid, selection, success, error, light, soft, heavy.
const strength: number[] = [65, 80, 28, 45, 85, 40, 45, 100];
const frequency: number[] = [50, 90, 68, 55, 35, 60, 20, 40];
const preset: string[] = [
  vibrator.HapticFeedback.EFFECT_HARD, vibrator.HapticFeedback.EFFECT_SHARP,
  vibrator.EffectId.EFFECT_CLOCK_TIMER, vibrator.HapticFeedback.EFFECT_NOTICE_SUCCESS,
  vibrator.HapticFeedback.EFFECT_NOTICE_FAILURE, vibrator.HapticFeedback.EFFECT_SOFT,
  vibrator.HapticFeedback.EFFECT_SOFT, vibrator.HapticFeedback.EFFECT_HARD
];

export async function haptic(kind: number): Promise<void> {
  if (!Number.isInteger(kind) || kind < 0 || kind >= strength.length) return;
  try {
    const pattern = new vibrator.VibratorPatternBuilder();
    pattern.addTransientEvent(0, { intensity: strength[kind], frequency: frequency[kind] });
    if (kind === 3) {
      pattern.addTransientEvent(85, { intensity: 80, frequency: 80 });
    } else if (kind === 4) {
      pattern.addTransientEvent(95, { intensity: 70, frequency: 35 });
      pattern.addTransientEvent(190, { intensity: 85, frequency: 35 });
    }
    await vibrator.startVibration({ type: 'pattern', pattern: pattern.build() }, { usage: 'touch' });
    return;
  } catch (err) {
    if ((err as BusinessError).code === 201) return;
  }
  try {
    let id = preset[kind];
    if (!await vibrator.isSupportEffect(id)) {
      if (kind !== 3 && kind !== 4) return;
      id = kind === 3 ? vibrator.HapticFeedback.EFFECT_SOFT : vibrator.HapticFeedback.EFFECT_HARD;
      if (!await vibrator.isSupportEffect(id)) return;
    }
    await vibrator.startVibration({ type: 'preset', effectId: id }, { usage: 'touch' });
  } catch (err) {
    // No motor or permission.
  }
}

export class Hardware {
  private available: boolean = false;
  private foreground: boolean = false;
  private generation: number = 0;
  private listener?: (sample: sensor.RotationVectorResponse) => void;
  private upright: boolean = false;
  private turn?: boolean;

  init(): void {
    if (canIUse('SystemCapability.Sensors.Sensor')) {
      try {
        sensor.getSingleSensorSync(sensor.SensorId.ROTATION_VECTOR);
        this.available = true;
      } catch (err) {
        this.available = false;
      }
    }
    this.windowChanged(undefined);
  }

  windowChanged(win: window.Window | undefined): void {
    let radius = 0;
    const phone = deviceInfo.deviceType === 'phone' || deviceInfo.deviceType === 'default';
    let upright = phone;
    if (win) {
      if (canIUse('SystemCapability.Window.SessionManager')) {
        try {
          const status = win.getWindowStatus();
          if (status === window.WindowStatusType.FLOATING || status === window.WindowStatusType.SPLIT_SCREEN ||
            status === window.WindowStatusType.MAXIMIZE) upright = false;
          // Only a floating window's own radius (vp), never the display's.
          if (status === window.WindowStatusType.FLOATING) radius = win.getWindowCornerRadius();
        } catch (err) {
          // The window manager need not provide a radius.
        }
      }
    }
    this.upright = upright;
    invar.hardware(this.available, phone, radius);
    if (this.turn !== undefined) this.setTurnable(win, this.turn);
  }

  setTurnable(win: window.Window | undefined, on: boolean): void {
    this.turn = on;
    if (!win || !this.upright) return;
    try {
      win.setPreferredOrientation(on ? window.Orientation.AUTO_ROTATION_RESTRICTED : window.Orientation.PORTRAIT)
        .catch(() => {});
    } catch (err) {
      // Some window modes do not support orientation requests.
    }
  }

  show(shown: boolean): void {
    this.foreground = shown;
    this.tilt(this.generation);
  }

  destroy(): void {
    this.available = false;
    this.foreground = false;
    this.tilt(0);
    invar.hardware(false, false, 0);
  }

  tilt(gen: number): void {
    this.generation = gen;
    if (canIUse('SystemCapability.Sensors.Sensor')) {
      const old = this.listener;
      this.listener = undefined;
      if (old) {
        try {
          sensor.off(sensor.SensorId.ROTATION_VECTOR, old);
        } catch (err) {
          // A callback already in flight is also rejected below.
        }
      }
      if (!gen || !this.foreground || !this.available) return;
      let last = 0;
      const receive = (sample: sensor.RotationVectorResponse): void => {
        if (this.listener !== receive) return;
        if (last > 0 && sample.timestamp >= last && sample.timestamp - last < 15000000) return;
        last = sample.timestamp;
        invar.tilt(gen, 2, sample.x, sample.y, sample.z, sample.w);
      };
      this.listener = receive;
      try {
        sensor.on(sensor.SensorId.ROTATION_VECTOR, receive, { interval: 16666667 });
      } catch (err) {
        this.listener = undefined;
        this.generation = 0;
        const code = (err as BusinessError).code;
        invar.tilt(gen, code === 201 ? 3 : (code === 801 || code === 14500102 ? 4 : 5), 0, 0, 0, 0);
      }
    }
  }
}
