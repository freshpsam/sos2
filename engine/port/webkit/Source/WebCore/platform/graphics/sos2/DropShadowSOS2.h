#pragma once

#include "FloatPoint.h"
#include "IntPoint.h"
#include "IntSize.h"
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkColor.h>
#include <skia/core/SkRefCnt.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

class SkCanvas;
class SkColorSpace;
class SkImage;

namespace WebCore {

// A drop shadow of one deviation, made from its source's alpha alone
// (DropShadowSOS2.cpp), for FEDropShadowSkiaApplier.
//
// Draws the shadow of `image`, which is drawn afterwards at sourcePosition,
// into a result of resultSize in `colorSpace` whose corner is the canvas's
// origin: the result's own buffer, or wherever the result is wanted
// (FilterImage::paintSOS2), at whole pixels. False, with nothing drawn, where
// Skia's filter has to draw it.
bool drawShadowOfAlpha(SkCanvas&, IntSize resultSize, sk_sp<SkColorSpace> colorSpace, const sk_sp<SkImage>& image, float sigma, SkColor, FloatPoint position, IntPoint sourcePosition);

} // namespace WebCore
