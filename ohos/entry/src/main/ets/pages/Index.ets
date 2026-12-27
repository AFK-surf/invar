import invar from 'libinvar_app.so';

const CUT = 1;
const COPY = 2;
const PASTE = 4;
const SELECT_ALL = 8;
const BAR = 40;
const GAP = 8;

// The whole page is the app's own drawing (packages/host/native/ohos_app.c), but for the menu over a field's words:
// the clipboard is read without a permission only where the system's own PasteButton was pressed.
@Entry
@Component
struct Index {
  @StorageLink('textMenu') menu: string = '';
  @State barWidth: number = 0;
  @State pageWidth: number = 0;

  onBackPress(): boolean {
    return invar.back();
  }

  // `menu`: the one its item was built for, which may have been put away or be another field's by now
  choose(what: number, menu: string): void {
    const told = menu.split(',');
    if (this.menu === menu) {
      this.menu = '';
    }
    invar.menu(what, Number(told[5]), Number(told[6]));
  }

  // where the menu is: over the words, else under them where there is no room
  place(menu: string): Position {
    const at = menu.split(',').map((n: string) => this.getUIContext().px2vp(Number(n)));
    const left = at[0] + at[2] / 2 - this.barWidth / 2;
    const over = at[1] - BAR - GAP;
    return {
      x: Math.max(GAP, Math.min(left, this.pageWidth - this.barWidth - GAP)),
      y: over >= GAP ? over : at[1] + at[3] + GAP
    };
  }

  @Builder
  item(words: Resource, what: number, menu: string) {
    Text(words)
      .fontSize(14)
      .fontColor($r('sys.color.font_primary'))
      .height(BAR)
      .padding({ left: 12, right: 12 })
      .onClick(() => this.choose(what, menu))
  }

  @Builder
  bar(offers: number, menu: string) {
    Row() {
      if (offers & CUT) {
        this.item($r('app.string.cut'), 14, menu)
      }
      if (offers & COPY) {
        this.item($r('app.string.copy'), 13, menu)
      }
      if (offers & PASTE) {
        PasteButton({ text: PasteDescription.PASTE, buttonType: ButtonType.Capsule })
          .fontSize(14)
          .fontWeight(FontWeight.Regular)
          .fontColor($r('sys.color.font_primary'))
          .backgroundColor($r('sys.color.comp_background_primary'))
          .height(BAR)
          // (refused, the words are still there for an app that holds the permission)
          .onClick(() => this.choose(0, menu))
      }
      if (offers & SELECT_ALL) {
        this.item($r('app.string.select_all'), 12, menu)
      }
    }
    .borderRadius(BAR / 2)
    .padding({ left: 4, right: 4 })
    .backgroundColor($r('sys.color.comp_background_primary'))
    .shadow(ShadowStyle.OUTER_DEFAULT_MD)
    .onSizeChange((_old: SizeOptions, size: SizeOptions) => {
      this.barWidth = Number(size.width);
    })
    .position(this.place(menu))
  }

  build() {
    Stack() {
      XComponent({ id: 'invar', type: XComponentType.SURFACE, libraryname: 'invar_app' })
        .width('100%')
        .height('100%')
        .focusable(true)
        .defaultFocus(true)
      // (built anew for each menu told: its items say which they were in)
      ForEach(this.menu === '' ? [] : [this.menu], (menu: string) => {
        this.bar(Number(menu.split(',')[4]), menu)
      }, (menu: string) => menu)
    }
    .width('100%')
    .height('100%')
    .onSizeChange((_old: SizeOptions, size: SizeOptions) => {
      this.pageWidth = Number(size.width);
    })
  }
}
