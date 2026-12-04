/*
 * gen_icon.m - 生成 LisuanMonitor 应用图标（金色 7G）
 *
 * 用法: gen_icon <像素尺寸> <输出.png>
 * 设计: macOS Big Sur 风格圆角方底（内容区 824/1024，圆角 22.37%），
 *       深色底 + 金色 "7G" 渐变字 + 金色柔和辉光。
 */

#import <Cocoa/Cocoa.h>
#import <CoreText/CoreText.h>
#include <stdio.h>
#include <stdlib.h>

static NSColor *srgb(CGFloat r, CGFloat g, CGFloat b, CGFloat a) {
    return [NSColor colorWithSRGBRed:r green:g blue:b alpha:a];
}

/* 把字符串转成字形轮廓路径（含 kerning），原点为基线左端 */
static CGMutablePathRef makeTextPath(NSString *str, CGFloat fontSize, CGFloat kern) {
    NSFont *nf = [NSFont systemFontOfSize:fontSize weight:NSFontWeightBlack];
    CTFontRef ctFont = (__bridge CTFontRef)nf;

    NSDictionary *attrs = @{
        (__bridge id)kCTFontAttributeName: (__bridge id)ctFont,
        (__bridge id)kCTKernAttributeName: @(kern),
    };
    NSAttributedString *as = [[NSAttributedString alloc] initWithString:str attributes:attrs];
    CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)as);

    CFArrayRef runs = CTLineGetGlyphRuns(line);
    CGMutablePathRef total = CGPathCreateMutable();

    CFIndex runCount = CFArrayGetCount(runs);
    for (CFIndex i = 0; i < runCount; i++) {
        CTRunRef run = (CTRunRef)CFArrayGetValueAtIndex(runs, i);
        CFDictionaryRef runAttrs = CTRunGetAttributes(run);
        CTFontRef runFont = (CTFontRef)CFDictionaryGetValue(runAttrs, kCTFontAttributeName);
        if (!runFont) runFont = ctFont;

        CFIndex gc = CTRunGetGlyphCount(run);
        for (CFIndex j = 0; j < gc; j++) {
            CGGlyph glyph;
            CGPoint pos;
            CTRunGetGlyphs(run, CFRangeMake(j, 1), &glyph);
            CTRunGetPositions(run, CFRangeMake(j, 1), &pos);
            CGPathRef gp = CTFontCreatePathForGlyph(runFont, glyph, NULL);
            if (gp) {
                CGAffineTransform t = CGAffineTransformMakeTranslation(pos.x, pos.y);
                CGPathAddPath(total, &t, gp);
                CGPathRelease(gp);
            }
        }
    }

    /* 注意：CTLineGetGlyphRuns 返回的数组归 line 所有，不能 release */
    CFRelease(line);
    return total;
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        CGFloat S = 1024.0;
        if (argc > 1) S = atof(argv[1]);
        NSString *outPath = (argc > 2) ? [NSString stringWithUTF8String:argv[2]]
                                       : @"icon_1024.png";

        NSBitmapImageRep *rep = [[NSBitmapImageRep alloc]
            initWithBitmapDataPlanes:NULL
                          pixelsWide:(NSInteger)S
                          pixelsHigh:(NSInteger)S
                       bitsPerSample:8
                     samplesPerPixel:4
                            hasAlpha:YES
                            isPlanar:NO
                      colorSpaceName:NSCalibratedRGBColorSpace
                         bytesPerRow:0
                        bitsPerPixel:0];
        [rep setSize:NSMakeSize(S, S)];

        NSGraphicsContext *gctx = [NSGraphicsContext graphicsContextWithBitmapImageRep:rep];
        [NSGraphicsContext saveGraphicsState];
        [NSGraphicsContext setCurrentContext:gctx];
        CGContextRef cg = gctx.CGContext;
        CGContextSetShouldAntialias(cg, true);
        CGContextClearRect(cg, CGRectMake(0, 0, S, S));

        /* ---------- 1. 圆角方底 ---------- */
        CGFloat inset = S * 0.0977;
        CGFloat m = S - 2 * inset;
        CGFloat radius = m * 0.2237;
        CGRect body = CGRectMake(inset, inset, m, m);
        NSBezierPath *bp = [NSBezierPath bezierPathWithRoundedRect:body
                                                           xRadius:radius
                                                           yRadius:radius];

        NSGradient *bg = [[NSGradient alloc] initWithColorsAndLocations:
            srgb(0.118, 0.141, 0.180, 1.0), 0.00,
            srgb(0.055, 0.065, 0.082, 1.0), 0.62,
            srgb(0.024, 0.027, 0.035, 1.0), 1.00,
            nil];
        [bg drawInBezierPath:bp angle:-90];

        /* 顶部微弱高光，做出玻璃/金属受光感 */
        [bp addClip];
        NSGradient *gloss = [[NSGradient alloc] initWithColorsAndLocations:
            srgb(1, 1, 1, 0.085), 0.0,
            srgb(1, 1, 1, 0.010), 0.55,
            srgb(1, 1, 1, 0.0),   1.0,
            nil];
        [gloss drawInRect:NSMakeRect(inset, inset, m, m) angle:-90];
        [NSGraphicsContext restoreGraphicsState];
        [NSGraphicsContext saveGraphicsState];
        [NSGraphicsContext setCurrentContext:gctx];

        /* ---------- 2. 金色 "7G" ---------- */
        /* 先按目标宽度反推字号，再生成最终路径（保证视觉尺寸稳定） */
        CGFloat targetW = m * 0.665;
        CGFloat fs = m * 0.60;
        CGFloat kernRatio = -0.022;
        CGMutablePathRef probe = makeTextPath(@"7G", fs, fs * kernRatio);
        CGRect pbb = CGPathGetPathBoundingBox(probe);
        CGPathRelease(probe);
        if (pbb.size.width > 0) {
            fs *= targetW / pbb.size.width;
        }

        CGMutablePathRef text = makeTextPath(@"7G", fs, fs * kernRatio);
        CGRect tb = CGPathGetPathBoundingBox(text);

        /* 居中：水平按 bbox 居中，垂直略上抬 ~1.5% 视觉更稳 */
        CGFloat dx = (S - tb.size.width) / 2.0 - tb.origin.x;
        CGFloat dy = (S - tb.size.height) / 2.0 - tb.origin.y + S * 0.014;
        CGAffineTransform place = CGAffineTransformMakeTranslation(dx, dy);
        CGPathRef placed = CGPathCreateCopyByTransformingPath(text, &place);
        CGRect placedBB = CGPathGetPathBoundingBox(placed);

        /* 2a. 金色辉光（阴影） */
        CGContextSaveGState(cg);
        CGContextSetShadowWithColor(cg,
            CGSizeMake(0, -S * 0.005),
            S * 0.028,
            srgb(0.98, 0.76, 0.26, 0.50).CGColor);
        CGContextAddPath(cg, placed);
        CGContextSetFillColorWithColor(cg, srgb(0.62, 0.42, 0.09, 1.0).CGColor);
        CGContextFillPath(cg);
        CGContextRestoreGState(cg);

        /* 2b. 金属渐变填充（裁到字形内） */
        CGContextSaveGState(cg);
        CGContextAddPath(cg, placed);
        CGContextClip(cg);
        NSGradient *gold = [[NSGradient alloc] initWithColorsAndLocations:
            srgb(1.000, 0.925, 0.678, 1.0), 0.00,   /* 顶部亮金 */
            srgb(0.976, 0.792, 0.365, 1.0), 0.34,
            srgb(0.878, 0.612, 0.153, 1.0), 0.72,
            srgb(0.686, 0.435, 0.078, 1.0), 1.00,   /* 底部暗金 */
            nil];
        [gold drawInRect:placedBB angle:-90];
        CGContextRestoreGState(cg);

        /* 2c. 字形顶部一道细高光，强化金属边缘 */
        CGContextSaveGState(cg);
        CGContextAddPath(cg, placed);
        CGContextClip(cg);
        CGFloat shineH = placedBB.size.height * 0.22;
        NSGradient *shine = [[NSGradient alloc] initWithColorsAndLocations:
            srgb(1.0, 0.99, 0.90, 0.42), 0.0,
            srgb(1.0, 0.99, 0.90, 0.0),  1.0,
            nil];
        [shine drawInRect:NSMakeRect(placedBB.origin.x,
                                     CGRectGetMaxY(placedBB) - shineH,
                                     placedBB.size.width, shineH)
                    angle:-90];
        CGContextRestoreGState(cg);

        /* ---------- 3. 边框 ---------- */
        NSBezierPath *edge = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(body, 0.75, 0.75)
                                                             xRadius:radius
                                                             yRadius:radius];
        edge.lineWidth = S * 0.0032;
        [srgb(1, 1, 1, 0.13) setStroke];
        [edge stroke];

        /* ---------- 4. 输出 ---------- */
        NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
        BOOL ok = [png writeToFile:outPath atomically:YES];
        printf("%s %s (%ldx%ld, %lu bytes)\n",
               ok ? "OK" : "FAIL", outPath.UTF8String,
               (long)rep.pixelsWide, (long)rep.pixelsHigh,
               (unsigned long)png.length);

        CGPathRelease(placed);
        CGPathRelease(text);
        [NSGraphicsContext restoreGraphicsState];
    }
    return 0;
}
