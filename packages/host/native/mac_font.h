CTFontRef mb_platform_font(double size, int weight, int mono) {
  NSFontWeight w = weight >= 700 ? NSFontWeightBold
                   : weight >= 600 ? NSFontWeightSemibold
                   : weight >= 500 ? NSFontWeightMedium
                                   : NSFontWeightRegular;
  // mono 1: the monospaced face; 2: the system face with its digits all one width (style & 32, as tnum)
  NSFont *f = mono == 1   ? [NSFont monospacedSystemFontOfSize:size weight:w]
              : mono == 2 ? [NSFont monospacedDigitSystemFontOfSize:size weight:w]
                          : [NSFont systemFontOfSize:size weight:w];
  return (CTFontRef)CFBridgingRetain(f);
}
