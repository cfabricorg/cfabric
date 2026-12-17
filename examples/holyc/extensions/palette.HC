class RGB {
    U8 r, g, b;
};

// Each call receives a copy, so the original palette stays intact.
RGB Invert(RGB color)
{
    color.r = 255 - color.r;
    color.g = 255 - color.g;
    color.b = 255 - color.b;
    return color;
}

U0 Hex(RGB color)
{
    "#%02X%02X%02X", color.r, color.g, color.b;
}

RGB palette[] = {{24, 48, 96}, {255, 128, 0}, {0, 192, 160}};
for (auto color : palette) {
    auto inverse = Invert(color);
    Hex(color);
    " -> ";
    Hex(inverse);
    '\n';
}
