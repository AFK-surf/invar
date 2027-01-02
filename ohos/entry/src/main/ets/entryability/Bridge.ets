import { common, Want, wantConstant } from '@kit.AbilityKit';
import { window } from '@kit.ArkUI';
import { hilog } from '@kit.PerformanceAnalysisKit';
import fs from '@ohos.file.fs';
import environment from '@ohos.file.environment';
import fileUri from '@ohos.file.fileuri';
import picker from '@ohos.file.picker';
import photos from '@ohos.file.photoAccessHelper';
import invar from 'libinvar_app.so';

// JSON in and JSON out. Return a string immediately or resolve it later.
// Throw or reject to fail the call. The C host owns each one-shot reply.
export type NativeHandler = (params: string) => string | Promise<string>;
const handlers = new Map<string, NativeHandler>();

export function registerNative(name: string, handler?: NativeHandler): void {
  if (!name || name.indexOf('\u0000') >= 0) throw new Error('invalid native name');
  if (handler) handlers.set(name, handler);
  else handlers.delete(name);
  invar.registerNative(name, handler !== undefined);
}

async function nativeCall(id: number, token: string, name: string, params: string): Promise<void> {
  try {
    const handler = handlers.get(name);
    if (!handler) throw new Error('no native call ' + name + ' in this app');
    const answer = await handler(params);
    invar.reply(id, token, true, answer);
  } catch (err) {
    invar.reply(id, token, false, String(err));
  }
}

function warn(err: Error): void {
  hilog.warn(0x1A7A, 'invar', 'system request failed: %{public}s', String(err));
}

async function selection(ctx: common.UIAbilityContext, kind: number): Promise<string[]> {
  const single = (kind & 64) !== 0;
  if ((kind & 15) === 1 && canIUse('SystemCapability.FileManagement.PhotoAccessHelper.Core')) {
    try {
      const options = new photos.PhotoSelectOptions();
      options.MIMEType = (kind & 128) !== 0 ?
        photos.PhotoViewMIMETypes.IMAGE_TYPE : photos.PhotoViewMIMETypes.IMAGE_VIDEO_TYPE;
      if (single) options.maxSelectNumber = 1;
      const result = await new photos.PhotoViewPicker().select(options);
      return result.photoUris;
    } catch (err) {
      throw new Error('photo selection failed: ' + String(err));
    }
  }
  if ((kind & 15) === 2 && canIUse('SystemCapability.FileManagement.UserFileService')) {
    const options = new picker.DocumentSelectOptions();
    if (single) options.maxSelectNumber = 1;
    if ((kind & 128) !== 0) {
      options.fileSuffixFilters = ['.jpg,.jpeg,.png,.webp,.gif,.bmp,.heic,.heif,.avif,.tif,.tiff,.svg'];
    }
    return new picker.DocumentViewPicker(ctx).select(options);
  }
  return [];
}

async function readPicked(id: number, kind: number, uri: string): Promise<number> {
  if (canIUse('SystemCapability.FileManagement.File.FileIO')) {
    try {
      const file = await fs.open(uri, fs.OpenMode.READ_ONLY);
      try {
        const st = await fs.stat(file.fd);
        if (!st.isFile() || st.size < 0 || st.size > 1073741824) return 0;
        const size = st.size;
        if ((kind & 16) !== 0 && ((kind & 32) !== 0 || size > 16777216)) {
          return invar.picked(id, file.name, file.fd, size, new ArrayBuffer(0));
        }
        const data = new ArrayBuffer(size);
        let pos = 0;
        while (pos < size) {
          const part = pos === 0 ? data : new ArrayBuffer(Math.min(size - pos, 1048576));
          const got = await fs.read(file.fd, part, { offset: pos });
          if (got <= 0) return 0;
          if (pos > 0) new Uint8Array(data).set(new Uint8Array(part, 0, got), pos);
          pos += got;
        }
        return invar.picked(id, file.name, -1, size, data);
      } finally {
        await fs.close(file);
      }
    } catch (err) {
      throw new Error('picked file read failed: ' + String(err));
    }
  }
  return 0;
}

async function pick(ctx: common.UIAbilityContext, id: number, kind: number, src: string): Promise<void> {
  const skipped: string[] = [];
  try {
    const uris: string[] = src ? [src] : await selection(ctx, kind);
    for (const uri of uris) {
      let status = 0;
      try {
        status = await readPicked(id, kind, uri);
      } catch (err) {
        warn(err as Error);
      }
      if (status < 0) {
        skipped.length = 0;
        break;
      }
      if (status === 0) skipped.push(uri.substring(uri.lastIndexOf('/') + 1));
    }
  } catch (err) {
    warn(err as Error);
  } finally {
    if (invar.pickDone(id) && skipped.length) {
      invar.post('system', '{"pick_skipped":{"pick":' + id + ',"names":' + JSON.stringify(skipped) + '}}');
    }
  }
}

// Only paths inside a fresh private staging directory come from the writer.
async function discard(path: string): Promise<void> {
  if (path && canIUse('SystemCapability.FileManagement.File.FileIO')) {
    try {
      await fs.unlink(path);
      await fs.rmdir(path.substring(0, path.lastIndexOf('/')));
    } catch (err) {
      warn(err as Error);
    }
  }
}

function shareFailed(name: string, reason: string): void {
  invar.post('system', '{"share_failed":{"name":' + JSON.stringify(name) +
    ',"reason":' + JSON.stringify(reason) + '}}');
}

async function share(ctx: common.UIAbilityContext, name: string, mime: string, path: string,
  text: string): Promise<void> {
  try {
    if (canIUse('SystemCapability.Ability.AbilityRuntime.Core') && canIUse('SystemCapability.Ability.AbilityBase')) {
      const params: Record<string, Object> = { 'ability.params.text': text, 'ohos.extra.param.key.shareAbstract': text };
      const want: Want = { action: 'ohos.want.action.sendData', type: mime || 'application/octet-stream',
        parameters: params };
      if (path) {
        if (canIUse('SystemCapability.FileManagement.AppFileService')) {
          const uri = fileUri.getUriFromPath(path);
          want.uri = uri;
          want.flags = wantConstant.Flags.FLAG_AUTH_READ_URI_PERMISSION;
          params['ability.params.stream'] = [uri];
        } else {
          throw new Error('file sharing unavailable');
        }
      }
      await ctx.startAbility(want);
      // The receiving app may open the cache URI after startAbility resolves.
      return;
    }
    throw new Error('sharing unavailable');
  } catch (err) {
    shareFailed(name, String(err));
    await discard(path);
  }
}

async function destination(ctx: common.UIAbilityContext, way: number, name: string, mime: string,
  path: string): Promise<string[]> {
  if (way === 3) {
    if (canIUse('SystemCapability.FileManagement.PhotoAccessHelper.Core') &&
        canIUse('SystemCapability.FileManagement.AppFileService')) {
      const dot = name.lastIndexOf('.');
      if (dot <= 0) throw new Error('missing media extension');
      const ext = name.substring(dot + 1).toLowerCase();
      const video = mime ? mime.startsWith('video/') :
        ['mp4', 'mov', 'm4v', 'webm', 'mkv', '3gp', 'avi', 'mpeg', 'mpg'].includes(ext);
      const config: photos.PhotoCreationConfig = {
        title: name.substring(0, dot), fileNameExtension: name.substring(dot + 1),
        photoType: video ? photos.PhotoType.VIDEO : photos.PhotoType.IMAGE
      };
      try {
        const helper = photos.getPhotoAccessHelper(ctx);
        try {
          return await helper.showAssetsCreationDialog([fileUri.getUriFromPath(path)], [config]);
        } finally {
          await helper.release();
        }
      } catch (err) {
        throw new Error('photo save failed: ' + String(err));
      }
    }
  }
  if (canIUse('SystemCapability.FileManagement.UserFileService')) {
    // Like other sandboxed mobile hosts, ask where to export a download.
    const options = new picker.DocumentSaveOptions();
    options.newFileNames = [name];
    return new picker.DocumentViewPicker(ctx).save(options);
  }
  throw new Error('save unavailable');
}

async function keep(ctx: common.UIAbilityContext, id: number, way: number, name: string, mime: string,
  path: string): Promise<void> {
  try {
    if (canIUse('SystemCapability.FileManagement.File.FileIO')) {
      const targets = await destination(ctx, way, name, mime, path);
      if (!targets.length) {
        invar.kept(id, 2, '');
        return;
      }
      const dest = await fs.open(targets[0], fs.OpenMode.WRITE_ONLY | fs.OpenMode.TRUNC);
      try {
        await fs.copyFile(path, dest.fd);
      } finally {
        await fs.close(dest);
      }
      invar.kept(id, 1, targets[0]);
    } else {
      invar.kept(id, -1, '');
    }
  } catch (err) {
    warn(err as Error);
    invar.kept(id, -1, '');
  } finally {
    await discard(path);
  }
}

export class Bridge {
  private main?: window.Window;
  private awake: boolean = false;
  private shares: Promise<void> = Promise.resolve();

  windowChanged(win: window.Window | undefined): void {
    this.main = win;
    if (win && this.awake) this.setAwake(true);
  }

  private setAwake(on: boolean): void {
    this.awake = on;
    if (this.main && canIUse('SystemCapability.WindowManager.WindowManager.Core')) {
      try {
        this.main.setWindowKeepScreenOn(on).catch(warn);
      } catch (err) {
        warn(err as Error);
      }
    }
  }

  install(ctx: common.UIAbilityContext): void {
    let downloads = '';
    if (canIUse('SystemCapability.FileManagement.File.Environment.FolderObtain')) {
      try {
        downloads = environment.getUserDownloadDir();
      } catch (err) {
        warn(err as Error);
      }
    }
    invar.bridge(ctx.cacheDir, downloads, ctx.filesDir,
      (op: string, id: number, option: number, name: string, mime: string, path: string, text: string): void => {
        if (op === 'native') nativeCall(id, path, name, text);
        else if (op === 'pick') pick(ctx, id, option, path);
        else if (op === 'keep') keep(ctx, id, option, name, mime, path);
        else if (op === 'share') {
          this.shares = this.shares.then(() => share(ctx, name, mime, path, text)).catch(warn);
        } else if (op === 'failed') shareFailed(name, text);
        else if (op === 'awake') this.setAwake(option !== 0);
      });
  }
}
