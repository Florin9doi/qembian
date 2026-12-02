// Recovered Belle FP2 (808) declarations, from the binaries; not EPL.
#ifndef RECOVERED_WSGRAPHICSCONTEXT_H
#define RECOVERED_WSGRAPHICSCONTEXT_H

#include <e32base.h>
#include <gdi.h>
#include <graphics/wsgraphicdrawer.h>

class CFbsBitmap;

// RECOVERED DECLARATION: object id, alfrenderstage ResolveObjectInterface 0x8718 returns iGc + 4 for 23.
const TUint KMWsGraphicsContext = 23;

// RECOVERED DECLARATION: MWsGraphicsContext. alfrenderstage secondary vtable of CAlfGraphicsContext
// (offset-to-top -4, address point 0x10C7C, the README's 0x10C80 is slot 1): [0] ord 15, then 67 slots
// 0xD4D4..0x1021C, null-terminated. The primary vtable 0x10B5C has the same methods at slot 3+(i-1); the
// stage's own calls confirm SetDrawMode (+0xAC), SetBrushStyle (+0xA4), SetClippingRegion (+0xA8),
// SetOrigin (+0xB0), SetPenColor (+0xB4), SetPenStyle (+0xB8), SetBrushColor (+0x9C), DrawRect (+0x64)
// (DrawTextCursor 0x899C). Names and argument shapes follow the module's recovered bodies (chunks 3-5).
// Enumerator values: the stage passes 0x20 for the pen draw mode, 1/0 for solid/null brush and pen, the
// same numbers as CGraphicsContext (SDK gdi.h), so the enums are expressed through it.
class MWsGraphicsContext : public MWsObjectProvider // alf 0x10C7C
    {
public:
    enum TDrawMode
        {
        EDrawModeAND = CGraphicsContext::EDrawModeAND, EDrawModeNOTAND = CGraphicsContext::EDrawModeNOTAND,
        EDrawModePEN = CGraphicsContext::EDrawModePEN, EDrawModeANDNOT = CGraphicsContext::EDrawModeANDNOT,
        EDrawModeXOR = CGraphicsContext::EDrawModeXOR, EDrawModeOR = CGraphicsContext::EDrawModeOR,
        EDrawModeNOTANDNOT = CGraphicsContext::EDrawModeNOTANDNOT, EDrawModeNOTXOR = CGraphicsContext::EDrawModeNOTXOR,
        EDrawModeNOTSCREEN = CGraphicsContext::EDrawModeNOTSCREEN, EDrawModeNOTOR = CGraphicsContext::EDrawModeNOTOR,
        EDrawModeNOTPEN = CGraphicsContext::EDrawModeNOTPEN, EDrawModeORNOT = CGraphicsContext::EDrawModeORNOT,
        EDrawModeNOTORNOT = CGraphicsContext::EDrawModeNOTORNOT, EDrawModeWriteAlpha = CGraphicsContext::EDrawModeWriteAlpha
        };
    enum TPenStyle
        {
        ENullPen = CGraphicsContext::ENullPen, ESolidPen = CGraphicsContext::ESolidPen,
        EDottedPen = CGraphicsContext::EDottedPen, EDashedPen = CGraphicsContext::EDashedPen,
        EDotDashPen = CGraphicsContext::EDotDashPen, EDotDotDashPen = CGraphicsContext::EDotDotDashPen
        };
    enum TBrushStyle
        {
        ENullBrush = CGraphicsContext::ENullBrush, ESolidBrush = CGraphicsContext::ESolidBrush,
        EPatternedBrush = CGraphicsContext::EPatternedBrush,
        EVerticalHatchBrush = CGraphicsContext::EVerticalHatchBrush,
        EForwardDiagonalHatchBrush = CGraphicsContext::EForwardDiagonalHatchBrush,
        EHorizontalHatchBrush = CGraphicsContext::EHorizontalHatchBrush,
        ERearwardDiagonalHatchBrush = CGraphicsContext::ERearwardDiagonalHatchBrush,
        ESquareCrossHatchBrush = CGraphicsContext::ESquareCrossHatchBrush,
        EDiamondCrossHatchBrush = CGraphicsContext::EDiamondCrossHatchBrush
        };
    enum TFillRule { EAlternate = CGraphicsContext::EAlternate, EWinding = CGraphicsContext::EWinding };
    typedef CGraphicsContext::TTextAlign TTextAlign;               // [inferred: same numbers as the SDK type]
    typedef CGraphicsContext::TTextParameters TTextParameters;     // [inferred]

    virtual void BitBlt(const TPoint& aDestPos, const CFbsBitmap& aSourceBitmap) = 0;                      // 1
    virtual void BitBlt(const TPoint& aDestPos, const CFbsBitmap& aSourceBitmap, const TRect& aSourceRect) = 0; // 2
    virtual void BitBltMasked(const TPoint& aDestPos, const CFbsBitmap& aSourceBitmap, const TRect& aSourceRect,
                              const CFbsBitmap& aMaskBitmap, TBool aInvertMask) = 0;                       // 3
    virtual void BitBltMasked(const TPoint& aDestPos, const CFbsBitmap& aSourceBitmap, const TRect& aSourceRect,
                              const CFbsBitmap& aMaskBitmap, const TPoint& aMaskPos) = 0;                  // 4
    virtual void ResetClippingRegion() = 0;                                                                // 5
    virtual void Clear() = 0;                                                                              // 6
    virtual void Clear(const TRect& aRect) = 0;                                                            // 7
    virtual void ResetBrushPattern() = 0;                                                                  // 8
    virtual void ResetFont() = 0;                                                                          // 9
    virtual void DrawArc(const TRect& aRect, const TPoint& aStart, const TPoint& aEnd) = 0;                // 10
    virtual void DrawPie(const TRect& aRect, const TPoint& aStart, const TPoint& aEnd) = 0;                // 11
    virtual void DrawBitmap(const TRect& aDestRect, const CFbsBitmap& aSourceBitmap) = 0;                  // 12
    virtual void DrawBitmap(const TRect& aDestRect, const CFbsBitmap& aSourceBitmap, const TRect& aSourceRect) = 0; // 13
    virtual void DrawBitmapMasked(const TRect& aDestRect, const CFbsBitmap& aSourceBitmap, const TRect& aSourceRect,
                                  const CFbsBitmap& aMaskBitmap, TBool aInvertMask) = 0;                   // 14
    virtual void DrawRoundRect(const TRect& aRect, const TSize& aEllipse) = 0;                             // 15
    virtual void DrawPolyLine(const TArray<TPoint>& aPointList) = 0;                                       // 16
    virtual void DrawPolyLineNoEndPoint(const TArray<TPoint>& aPointList) = 0;                             // 17
    virtual void DrawPolygon(const TArray<TPoint>& aPointList, TFillRule aFillRule) = 0;                   // 18
    virtual void DrawEllipse(const TRect& aRect) = 0;                                                      // 19
    virtual void DrawLine(const TPoint& aStart, const TPoint& aEnd) = 0;                                   // 20
    virtual void DrawLineTo(const TPoint& aPoint) = 0;                                                     // 21
    virtual void DrawLineBy(const TPoint& aVector) = 0;                                                    // 22
    virtual void DrawRect(const TRect& aRect) = 0;                                                         // 23
    virtual void DrawText(const TDesC& aText, const TTextParameters* aParam) = 0;                          // 24
    virtual void DrawText(const TDesC& aText, const TTextParameters* aParam, const TPoint& aPosition) = 0; // 25
    virtual void DrawText(const TDesC& aText, const TTextParameters* aParam, const TRect& aClipRect) = 0;  // 26
    virtual void DrawText(const TDesC& aText, const TTextParameters* aParam, const TRect& aClipFillRect,
                          TInt aBaselineOffset, TTextAlign aHrz, TInt aMargin) = 0;                        // 27
    virtual void DrawTextVertical(const TDesC& aText, const TTextParameters* aParam, TBool aUp) = 0;       // 28
    virtual void DrawTextVertical(const TDesC& aText, const TTextParameters* aParam, const TPoint& aPosition,
                                  TBool aUp) = 0;                                                          // 29
    virtual void DrawTextVertical(const TDesC& aText, const TTextParameters* aParam, const TRect& aClipRect,
                                  TBool aUp) = 0;                                                          // 30
    virtual void DrawTextVertical(const TDesC& aText, const TTextParameters* aParam, const TRect& aClipRect,
                                  TInt aBaselineOffset, TBool aUp, TTextAlign aVert, TInt aMargin) = 0;    // 31
    virtual void DrawTextVertical(const TDesC& aText, const TTextParameters* aParam, const TRect& aClipRect,
                                  TInt aBaselineOffset, TInt aTextWidth, TBool aUp, TTextAlign aVert,
                                  TInt aMargin) = 0;                                                       // 32
    virtual void MoveTo(const TPoint& aPoint) = 0;                                                         // 33
    virtual void MoveBy(const TPoint& aVector) = 0;                                                        // 34
    virtual void Plot(const TPoint& aPoint) = 0;                                                           // 35
    virtual void Reset() = 0;                                                                              // 36
    virtual void SetBrushColor(const TRgb& aColor) = 0;                                                    // 37
    virtual void SetBrushOrigin(const TPoint& aOrigin) = 0;                                                // 38
    virtual void SetBrushStyle(TBrushStyle aBrushStyle) = 0;                                               // 39
    virtual void SetClippingRegion(const TRegion& aRegion) = 0;                                            // 40
    virtual void SetDrawMode(TDrawMode aDrawMode) = 0;                                                     // 41
    virtual void SetOrigin(const TPoint& aPoint) = 0;                                                      // 42
    virtual void SetPenColor(const TRgb& aColor) = 0;                                                      // 43
    virtual void SetPenStyle(TPenStyle aPenStyle) = 0;                                                     // 44
    virtual void SetPenSize(const TSize& aSize) = 0;                                                       // 45
    virtual void SetTextShadowColor(const TRgb& aColor) = 0;                                               // 46
    virtual void SetCharJustification(TInt aExcessWidth, TInt aNumChars) = 0;                              // 47
    virtual void SetWordJustification(TInt aExcessWidth, TInt aNumGaps) = 0;                               // 48
    virtual void SetUnderlineStyle(TFontUnderline aUnderlineStyle) = 0;                                    // 49
    virtual void SetStrikethroughStyle(TFontStrikethrough aStrikethroughStyle) = 0;                        // 50
    virtual void SetBrushPattern(const CFbsBitmap& aBitmap) = 0;                                           // 51
    virtual void SetBrushPattern(TInt aFbsBitmapHandle) = 0;                                               // 52
    virtual void SetFont(const CFont* aFont) = 0;                                                          // 53
    virtual void CopyRect(const TPoint& aOffset, const TRect& aRect) = 0;                                  // 54
    virtual void UpdateJustification(const TDesC& aText, const TTextParameters* aParam) = 0;               // 55
    virtual void UpdateJustificationVertical(const TDesC& aText, const TTextParameters* aParam, TBool aUp) = 0; // 56
    virtual void SetFontNoDuplicate(const CFont* aFont) = 0;                                               // 57
    virtual TBool HasBrushPattern() const = 0;                                                             // 58
    virtual TBool HasFont() const = 0;                                                                     // 59
    virtual TRgb BrushColor() const = 0;                                                                   // 60
    virtual TRgb PenColor() const = 0;                                                                     // 61
    virtual TRgb TextShadowColor() const = 0;                                                              // 62
    virtual TPoint Origin() const = 0;                                                                     // 63
    virtual TInt GetError() = 0;                                                                           // 64
    virtual const TRegion& ClippingRegion() = 0;                                                           // 65
    virtual TInt Push() = 0;                                                                               // 66
    virtual void Pop() = 0;                                                                                // 67
    };

#endif // RECOVERED_WSGRAPHICSCONTEXT_H
