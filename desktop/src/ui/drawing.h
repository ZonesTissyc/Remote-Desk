#pragma once

#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>

namespace ui {

using namespace Gdiplus;

inline const Color ink(30, 36, 47);
inline const Color muted(79, 89, 105);
inline const Color paper(252, 252, 253);
inline const Color action(40, 79, 155);
inline const Color white(255, 255, 255);
inline const Color line(176, 187, 201);
inline const Color footer(243, 245, 248);
inline const Color separator(218, 224, 232);
inline const Color danger(167, 40, 39);

inline void roundedPath(GraphicsPath& path, RectF rect, float radius) {
    const float diameter = radius * 2;
    path.AddArc(rect.X, rect.Y, diameter, diameter, 180, 90);
    path.AddArc(rect.GetRight() - diameter, rect.Y, diameter, diameter, 270, 90);
    path.AddArc(rect.GetRight() - diameter, rect.GetBottom() - diameter, diameter, diameter, 0, 90);
    path.AddArc(rect.X, rect.GetBottom() - diameter, diameter, diameter, 90, 90);
    path.CloseFigure();
}

inline void box(Graphics& graphics, RectF rect, float radius, Color fill,
                Color border = Color(0, 0, 0, 0), float thickness = 1) {
    GraphicsPath path;
    roundedPath(path, rect, radius);
    SolidBrush brush(fill);
    graphics.FillPath(&brush, &path);
    if (border.GetA() != 0) {
        Pen pen(border, thickness);
        graphics.DrawPath(&pen, &path);
    }
}

inline void text(Graphics& graphics, const wchar_t* value, RectF rect, float size,
                 Color color, bool bold = false) {
    Font font(L"Microsoft YaHei UI", size, bold ? FontStyleBold : FontStyleRegular, UnitPixel);
    StringFormat format;
    format.SetLineAlignment(StringAlignmentCenter);
    format.SetFormatFlags(StringFormatFlagsNoWrap);
    format.SetTrimming(StringTrimmingEllipsisCharacter);
    SolidBrush brush(color);
    graphics.DrawString(value, -1, &font, rect, &format, &brush);
}

inline void stroke(Graphics& graphics, float x1, float y1, float x2, float y2,
                   Color color, float width = 1) {
    Pen pen(color, width);
    pen.SetStartCap(LineCapRound);
    pen.SetEndCap(LineCapRound);
    graphics.DrawLine(&pen, x1, y1, x2, y2);
}

inline void dot(Graphics& graphics, float x, float y, float radius, Color color) {
    SolidBrush brush(color);
    graphics.FillEllipse(&brush, x - radius, y - radius, radius * 2, radius * 2);
}

} // namespace ui
