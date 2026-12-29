// Draws the app icon and writes Kliq.icns, Kliq.ico and Kliq.png. Run scripts/make-icon.sh.
#import <AppKit/AppKit.h>

static NSData *draw(int px, BOOL mac) {
    NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL pixelsWide:px pixelsHigh:px
        bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO colorSpaceName:NSCalibratedRGBColorSpace bytesPerRow:0 bitsPerPixel:0];
    rep = [rep bitmapImageRepByRetaggingWithColorSpace:NSColorSpace.sRGBColorSpace];
    [NSGraphicsContext saveGraphicsState];
    NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithBitmapImageRep:rep];
    CGContextRef c = NSGraphicsContext.currentContext.CGContext;
    CGContextScaleCTM(c, px / 1024.0, px / 1024.0);
    // macOS icons keep a margin inside their square; other systems use the whole of it.
    CGFloat m = mac ? 100 : 24, side = 1024 - 2 * m, r = side * 0.2247;
    NSBezierPath *body = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(m, m, side, side) xRadius:r yRadius:r];
    if (mac) {
        [NSGraphicsContext saveGraphicsState];
        NSShadow *shadow = [NSShadow new];
        shadow.shadowColor = [NSColor colorWithWhite:0 alpha:0.28];
        shadow.shadowBlurRadius = 22 * px / 1024.0;
        shadow.shadowOffset = NSMakeSize(0, -10 * px / 1024.0);
        [shadow set];
        [NSColor.blackColor set];
        [body fill];
        [NSGraphicsContext restoreGraphicsState];
    }
    NSGradient *blue = [[NSGradient alloc] initWithStartingColor:[NSColor colorWithSRGBRed:0.33 green:0.71 blue:1 alpha:1]
                                                     endingColor:[NSColor colorWithSRGBRed:0 green:0.42 blue:0.96 alpha:1]];
    [blue drawInBezierPath:body angle:-90];
    // Four corners of a frame around a dot.
    CGContextTranslateCTM(c, 512, 512);
    CGContextScaleCTM(c, side / 824, side / 824);
    [NSColor.whiteColor set];
    CGFloat a = 208, arm = 104, bend = 74;
    for (int i = 0; i < 4; i++) {
        NSBezierPath *corner = [NSBezierPath bezierPath];
        corner.lineWidth = 52;
        corner.lineCapStyle = NSLineCapStyleRound;
        [corner moveToPoint:NSMakePoint(a, a - bend - arm + 40)];
        [corner lineToPoint:NSMakePoint(a, a - bend)];
        [corner appendBezierPathWithArcWithCenter:NSMakePoint(a - bend, a - bend) radius:bend startAngle:0 endAngle:90];
        [corner lineToPoint:NSMakePoint(a - bend - arm + 40, a)];
        [corner stroke];
        CGContextRotateCTM(c, M_PI_2);
    }
    [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(-62, -62, 124, 124)] fill];
    [NSGraphicsContext restoreGraphicsState];
    return [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
}

static void put16(NSMutableData *d, uint16_t v) { [d appendBytes:&v length:2]; }
static void put32(NSMutableData *d, uint32_t v) { [d appendBytes:&v length:4]; }

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) return 1;
        NSString *dir = @(argv[1]), *set = [dir stringByAppendingPathComponent:@"Kliq.iconset"];
        [NSFileManager.defaultManager createDirectoryAtPath:set withIntermediateDirectories:YES attributes:nil error:nil];
        for (NSNumber *n in @[ @16, @32, @128, @256, @512 ]) {
            int s = n.intValue;
            [draw(s, YES) writeToFile:[set stringByAppendingFormat:@"/icon_%dx%d.png", s, s] atomically:YES];
            [draw(s * 2, YES) writeToFile:[set stringByAppendingFormat:@"/icon_%dx%d@2x.png", s, s] atomically:YES];
        }
        [draw(512, NO) writeToFile:[dir stringByAppendingPathComponent:@"Kliq.png"] atomically:YES];
        // An .ico is a list of PNG files behind a small table.
        NSArray<NSNumber *> *sizes = @[ @16, @20, @24, @32, @48, @64, @256 ];
        NSMutableData *ico = [NSMutableData data], *body = [NSMutableData data];
        put16(ico, 0); put16(ico, 1); put16(ico, (uint16_t)sizes.count);
        for (NSNumber *n in sizes) {
            NSData *png = draw(n.intValue, NO);
            uint8_t head[4] = { (uint8_t)(n.intValue & 255), (uint8_t)(n.intValue & 255), 0, 0 };
            [ico appendBytes:head length:4];
            put16(ico, 1); put16(ico, 32);
            put32(ico, (uint32_t)png.length);
            put32(ico, (uint32_t)(6 + 16 * sizes.count + body.length));
            [body appendData:png];
        }
        [ico appendData:body];
        [ico writeToFile:[dir stringByAppendingPathComponent:@"Kliq.ico"] atomically:YES];
        return 0;
    }
}
