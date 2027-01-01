// GPL-3.0-or-later; see THIRD_PARTY_ATTRIBUTION.md.
//
// HD composite: the Plume port of kPresentFragment's hdMode path
// (src/melonds_compute/PresentShaders.h). The 2D compositor resolves the DS
// layer stack with the 3D layer removed and hands over the top two survivors
// per native pixel (NdsGpu2dHdFrame); this shader re-inserts the 3D layer
// from the Plume raster and finishes the DS blend in integer arithmetic.
//
// The 2D surfaces are native (width x 192) and the 3D raster is whatever
// size the host chose, with no whole-multiple relation between the two: both
// are addressed from the same uv, so a 5.625x raster composes exactly like a
// 6x one. RenderXPos is a native-pixel scroll, applied here in raster pixels.
//
// A view taller than 192 lines (Ver+, outputHeight) has the 2D surfaces in
// its middle 192 rows and only the backdrop, with the 3D in front, above and
// below; the raster covers the whole view. A view wider than the surfaces
// (outputViewWidth, its 3D lines squeezed) has them in its middle columns
// the same way.
//
// A screenshot splits the frame in two (capture): the game, with the 2D
// layers in front of the 3D layer left out (1), and those layers alone over
// transparency (2). On a DS screen with 3D, what is in front of it is the UI:
// menus, text boxes, the HUD. The host hands tex3d over as the 3D drawn
// without its pixel-space (orthographic) polygons for 1, and with only those
// for 2: a game that draws its text boxes with the 3D engine draws them so.
// For 2 texWorld is the first one, so a UI layer blended over the world (a
// translucent sky band, a fade) comes out at its own weight, not solid. The
// UI comes out premultiplied, as the host stacks more UI over it.

struct VSOutput {
    float4 position : SV_POSITION;
    float2 uv : TEXCOORD0;
};

[[vk::binding(0, 0)]] Texture2D<float4> tex3d : register(t0);   // RGB6/A5 normalised
// Both HD layer surfaces in one RGBA32UI texture: top in xy, below in zw
// (Plume maps no RG32UI format on Vulkan).
[[vk::binding(1, 0)]] Texture2D<uint4> texLayers : register(t1);
// A screenshot's UI (capture 2): the 3D without its pixel-space polygons.
// Otherwise tex3d again.
[[vk::binding(2, 0)]] Texture2D<float4> texWorld : register(t2);

[[vk::push_constant]]
struct Constants {
    uint outputWidth;
    uint renderXPos;
    uint bldcnt;
    uint masterBright;
    uint eva;
    uint evb;
    uint evy;
    uint priority3d;
    uint order3d;
    uint outputHeight;   // the view's native lines; 0 or 192 = the surfaces'
    uint backdrop;       // the backdrop as a surface texel, for the rows
    uint backdropMeta;   // above and below them
    uint outputViewWidth; // the view's columns; 0 or the surfaces' = theirs
    uint capture;         // 0 the frame, 1 the game only, 2 the UI only
    uint surfaceWidth;    // the sizes of the 2D surfaces and of the 3D raster:
    uint surfaceHeight;   // asking the textures is a texture operation each
    uint rasterWidth;
    uint rasterHeight;
    float uiX, uiY, uiW, uiH;   // PSUi: where its picture is in the view, 0..1;
                                // PSRaster: uiW, uiH = the output's size
} constants;

// The products as floats, exact for numbers this small: integer multiplication
// is very slow on the Switch (gx.hlsl, gWidthShift). uint() rounds down, as the
// shifts of the DS's own arithmetic do.
uint3 Blend16(uint3 a, uint3 b, uint ca, uint cb) {
    return min(uint3((float3(a) * float(ca) + float3(b) * float(cb) + 8.0) / 16.0), 63u);
}

uint3 Blend5(uint3 a, uint3 b, uint alpha) {
    const uint ca = alpha + 1u;
    if (ca == 32u) return a;
    return min(uint3((float3(a) * float(ca) + float3(b) * float(32u - ca) + 16.0) / 32.0), 63u);
}

uint3 Brighten(uint3 c, uint factor, uint bias) {
    return min(c + uint3((float3(63u - c) * float(factor) + float(bias)) / 16.0), 63u);
}

uint3 Darken(uint3 c, uint factor, uint bias) {
    return c - uint3((float3(c) * float(factor) + float(bias)) / 16.0);
}

struct Layer {
    uint3 color;
    uint target;
    bool effects;
    uint alpha;    // 0 = no alpha blend, 1..16 = OBJ alpha, 255 = EVA/EVB
    uint alpha5;   // only the 3D layer: its own 5 bit coverage
    uint priority;
    uint order;
};

Layer UnpackLayer(uint2 texel) {
    Layer l;
    l.color = uint3(texel.x & 63u, (texel.x >> 8) & 63u, (texel.x >> 16) & 63u);
    l.target = texel.y & 63u;
    l.effects = (texel.y & 128u) != 0u;
    l.alpha = (texel.y >> 8) & 255u;
    l.alpha5 = 0u;
    l.priority = (texel.y >> 16) & 255u;
    l.order = (texel.y >> 24) & 255u;
    return l;
}

bool Ahead(Layer a, Layer b) {
    return a.priority < b.priority || (a.priority == b.priority && a.order < b.order);
}

// Mirrors compose() in gpu2d.cpp, including the 3D layer's forced per-pixel
// 5 bit blend whenever the pixel behind it is a second target.
uint3 ComposeLayers(Layer top, Layer below) {
    const uint bldcnt = constants.bldcnt;
    const uint target2 = below.target << 8;
    const uint mode = (bldcnt >> 6) & 3u;
    if (top.alpha5 != 0u) {
        if ((bldcnt & target2) != 0u) return Blend5(top.color, below.color, top.alpha5);
        if (top.effects && (bldcnt & top.target) != 0u) {
            if (mode == 2u) return Brighten(top.color, constants.evy, 8u);
            if (mode == 3u) return Darken(top.color, constants.evy, 7u);
        }
        return top.color;
    }
    if (top.alpha != 0u && (bldcnt & target2) != 0u) {
        const uint eva1 = top.alpha == 255u ? constants.eva : top.alpha;
        const uint evb1 = top.alpha == 255u ? constants.evb : 16u - eva1;
        return Blend16(top.color, below.color, eva1, evb1);
    }
    if (top.effects && (bldcnt & top.target) != 0u) {
        if (mode == 1u && (bldcnt & target2) != 0u)
            return Blend16(top.color, below.color, constants.eva, constants.evb);
        if (mode == 2u) return Brighten(top.color, constants.evy, 8u);
        if (mode == 3u) return Darken(top.color, constants.evy, 7u);
    }
    return top.color;
}

float4 PSMain(VSOutput input) : SV_TARGET {
    const uint nativeW = constants.surfaceWidth, nativeH = constants.surfaceHeight;
    const uint hiW = constants.rasterWidth, hiH = constants.rasterHeight;
    const float2 nativeSize = float2(nativeW, nativeH);
    const float2 hiSize = float2(hiW, hiH);
    const float viewH = float(max(constants.outputHeight, nativeH));
    const float viewW = float(max(constants.outputViewWidth, nativeW));
    const float bandY = input.uv.y * viewH - (viewH - float(nativeH)) * 0.5;
    const float bandX = input.uv.x * viewW - (viewW - float(nativeW)) * 0.5;
    const bool inBand = bandY >= 0.0 && bandY < float(nativeH) &&
                        bandX >= 0.0 && bandX < float(nativeW);
    const int2 dst = int2(clamp(float2(bandX, bandY), 0.0, nativeSize - 1.0));
    const int2 dstHi = int2(clamp(input.uv * hiSize, 0.0, hiSize - 1.0));

    // Raster pixels per native pixel, horizontally.
    const float ratio = hiSize.x / float(max(constants.outputWidth, 1u));
    int sx = dstHi.x;
    bool off = false;
    const uint xpos = constants.renderXPos;
    if (xpos != 0u) {
        if ((xpos & 0x100u) != 0u) {
            const int shift = int(round(float(min(int(constants.outputWidth), 512 - int(xpos))) * ratio));
            off = dstHi.x < shift;
            sx = dstHi.x - shift;
        } else {
            sx = dstHi.x + int(round(float(xpos) * ratio));
            off = sx >= int(hiW);
        }
    }

    const uint4 layers = inBand
        ? texLayers.Load(int3(dst, 0))
        : uint4(constants.backdrop, constants.backdropMeta,
                constants.backdrop, constants.backdropMeta);
    const uint2 topTexel = layers.xy;
    const uint bm = constants.masterBright >> 14;
    // The 3D where the long way would read it.
    const bool show3d = !off && (topTexel.y & 64u) == 0u;
    float4 hi = float4(0.0, 0.0, 0.0, 0.0);
    [branch] if (show3d) hi = tex3d.Load(int3(sx, dstHi.y, 0));
    // Most pixels: opaque 3D in front of both 2D layers with no brightness
    // effect. It hides them whatever the blending (Blend5 at full alpha), and
    // its RGB6 texel is already the byte the long way ends with.
    [branch] if (show3d && constants.capture == 0u &&
                 bm != 1u && bm != 2u && hi.a > 30.5 / 31.0) {
        const uint priority = (topTexel.y >> 16) & 255u;
        const uint order = (topTexel.y >> 24) & 255u;
        const bool ahead = constants.priority3d < priority ||
                           (constants.priority3d == priority && constants.order3d < order);
        const bool brightness = (topTexel.y & 128u) != 0u && (constants.bldcnt & 1u) != 0u &&
                                (constants.bldcnt & 0x80u) != 0u;
        if (ahead && !brightness) return float4(hi.rgb, 1.0);
    }
    Layer top = UnpackLayer(topTexel);
    Layer below = UnpackLayer(layers.zw);
    const bool effects = top.effects;
    // The 3D layer's place in the stack: a 2D layer ahead of it is UI.
    Layer place = (Layer)0;
    place.priority = constants.priority3d;
    place.order = constants.order3d;
    if (constants.capture == 1u) {
        // The UI goes before the 3D comes in: with two UI layers here (text
        // over its box) the 3D would be third, and dropped.
        const Layer back = UnpackLayer(uint2(constants.backdrop, constants.backdropMeta));
        if (Ahead(below, place)) below = back;
        if (Ahead(top, place)) { top = below; below = back; }
    }
    // Capture 2: whether the 3D here is the UI's (tex3d) or the world's.
    bool ui3d = false;
    if (show3d) {
        uint a5 = uint(round(hi.a * 31.0));
        if (constants.capture == 2u) {
            ui3d = a5 != 0u;
            if (!ui3d) {
                hi = texWorld.Load(int3(sx, dstHi.y, 0));
                a5 = uint(round(hi.a * 31.0));
            }
        }
        if (a5 != 0u) {
            Layer l3;
            l3.color = uint3(round(hi.rgb * 63.0));
            l3.target = 1u;          // BG0 / 3D is BLDCNT first target 0
            l3.effects = effects;
            l3.alpha = 0u;
            l3.alpha5 = a5;
            l3.priority = constants.priority3d;
            l3.order = constants.order3d;
            // (priority, order) is a total order, so inserting last yields
            // the pair the CPU path picks.
            if (Ahead(l3, top)) { below = top; top = l3; }
            else if (Ahead(l3, below)) { below = l3; }
        }
    }
    float alpha = 1.0;
    float scale = 1.0;   // the colour's weight against its coverage
    uint3 c;
    if (constants.capture != 2u) {
        c = ComposeLayers(top, below);
    } else {
        // A 2D layer (not the 3D, alpha5 0) ahead of the 3D layer's place.
        const bool topUi = top.alpha5 == 0u ? Ahead(top, place) : ui3d;
        const bool belowUi = below.alpha5 == 0u ? Ahead(below, place) : ui3d;
        if (!topUi) {
            return float4(0.0, 0.0, 0.0, 0.0);
        } else if (belowUi) {
            c = ComposeLayers(top, below);
        } else if (top.alpha5 != 0u) {
            // The 3D's pixel-space polygons (the game's text boxes and HUD)
            // over the game, at their own coverage.
            c = top.color;
            alpha = float(top.alpha5) / 31.0;
        } else {
            // A 2D layer over the game, blended with it or not.
            const uint target2 = below.target << 8;
            const uint bldcnt = constants.bldcnt;
            uint eva1 = 16u, evb1 = 0u;
            if (top.alpha != 0u && (bldcnt & target2) != 0u) {
                eva1 = top.alpha == 255u ? constants.eva : top.alpha;
                evb1 = top.alpha == 255u ? constants.evb : 16u - eva1;
            } else if (top.effects && (bldcnt & top.target) != 0u &&
                       ((bldcnt >> 6) & 3u) == 1u && (bldcnt & target2) != 0u) {
                eva1 = constants.eva;
                evb1 = constants.evb;
            }
            if (evb1 == 0u) {
                c = ComposeLayers(top, below);
            } else {
                // top * eva + game * evb, as premultiplied colour over the
                // game: coverage 1 - evb, colour scaled to eva.
                c = top.color;
                alpha = 1.0 - min(float(evb1), 16.0) / 16.0;
                scale = alpha > 0.0 ? min(float(min(eva1, 16u)) / 16.0 / alpha, 1.0) : 0.0;
            }
        }
    }
    const uint bf = min(constants.masterBright & 31u, 16u);
    if (bm == 1u) c = Brighten(c, bf, 0u);
    else if (bm == 2u) c = Darken(c, bf, 15u);
    // The UI is drawn premultiplied (the host turns it back to straight).
    alpha = min(alpha, 1.0);
    return float4(float3(c) / 63.0 * alpha * scale, alpha);
}

// The title's UI polygons (nds_plume3d_ui), tex3d here, over the finished
// picture at the window's own resolution: the 3D layer where they are, with
// the brightness and the 2D in front of it that the 3D gets. Premultiplied.
float4 PSUi(VSOutput input) : SV_TARGET {
    const int2 size = int2(int(constants.rasterWidth), int(constants.rasterHeight));
    const int2 p = clamp(int2(input.uv * float2(size)), int2(0, 0), size - 1);
    const float4 hi = tex3d.Load(int3(p, 0));
    const float4 nothing = float4(0.0, 0.0, 0.0, 0.0);
    if (hi.a < 0.5 / 31.0) return nothing;

    const float2 nativeSize = float2(constants.surfaceWidth, constants.surfaceHeight);
    const float2 view = max(float2(constants.outputViewWidth, constants.outputHeight), nativeSize);
    const float2 uv = float2(constants.uiX, constants.uiY) +
                      input.uv * float2(constants.uiW, constants.uiH);
    const float2 band = uv * view - (view - nativeSize) * 0.5;
    const bool inBand = all(band >= float2(0.0, 0.0)) && all(band < nativeSize);
    const uint4 layers = inBand
        ? texLayers.Load(int3(int2(band), 0))
        : uint4(constants.backdrop, constants.backdropMeta,
                constants.backdrop, constants.backdropMeta);
    if ((layers.y & 64u) != 0u) return nothing;   // no 3D here
    const Layer top = UnpackLayer(layers.xy);
    const Layer below = UnpackLayer(layers.zw);
    Layer ui;
    ui.color = uint3(round(hi.rgb * 63.0));
    ui.target = 1u;
    ui.effects = top.effects;
    ui.alpha = 0u;
    ui.alpha5 = 31u;   // its coverage is the blend with the picture
    ui.priority = constants.priority3d;
    ui.order = constants.order3d;
    uint3 c;
    if (Ahead(top, ui)) {
        // Behind a 2D layer: it shows only through one blended with it.
        const uint bldcnt = constants.bldcnt;
        const bool blended = (bldcnt & (ui.target << 8)) != 0u &&
            (top.alpha != 0u || (top.effects && (bldcnt & top.target) != 0u &&
                                 ((bldcnt >> 6) & 3u) == 1u));
        if (!blended || Ahead(below, ui)) return nothing;
        c = ComposeLayers(top, ui);
    } else {
        c = ComposeLayers(ui, top);
    }
    const uint bm = constants.masterBright >> 14;
    const uint bf = min(constants.masterBright & 31u, 16u);
    if (bm == 1u) c = Brighten(c, bf, 0u);
    else if (bm == 2u) c = Darken(c, bf, 15u);
    return float4(float3(c) / 63.0 * hi.a, hi.a);
}

// The 3D raster (tex3d) at another size, for a composite at the window's
// resolution: a denser one is box resolved (every texel whose centre falls in
// the output pixel), a sparser one filtered. Colours are weighted by their
// alpha, so nothing bleeds in from where there is no 3D.
float4 PSRaster(VSOutput input) : SV_TARGET {
    const int2 size = int2(int(constants.rasterWidth), int(constants.rasterHeight));
    const float2 target = float2(constants.uiW, constants.uiH);
    float4 sum = float4(0.0, 0.0, 0.0, 0.0);
    float covered = 0.0;
    if (any(float2(size) > target)) {
        const float2 ratio = float2(size) / target;
        const float2 p = floor(input.uv * target);
        const int2 lo = min(int2(ceil(p * ratio - 0.5)), size - 1);
        int2 hi = max(int2(ceil((p + 1.0) * ratio - 0.5)), lo + 1);
        hi = min(min(hi, lo + 16), size);
        for (int y = lo.y; y < hi.y; ++y)
            for (int x = lo.x; x < hi.x; ++x) {
                const float4 t = tex3d.Load(int3(x, y, 0));
                sum += float4(t.rgb * t.a, t.a);
                covered += t.a > 0.0 ? 1.0 : 0.0;
            }
        const float weight = 1.0 / float((hi.x - lo.x) * (hi.y - lo.y));
        sum *= weight;
        covered *= weight;
    } else {
        const float2 at = input.uv * float2(size) - 0.5;
        const int2 base = int2(floor(at));
        const float2 f = at - floor(at);
        for (int i = 0; i < 4; ++i) {
            const int2 o = int2(i & 1, i >> 1);
            const float weight = (o.x != 0 ? f.x : 1.0 - f.x) * (o.y != 0 ? f.y : 1.0 - f.y);
            const float4 t = tex3d.Load(int3(clamp(base + o, int2(0, 0), size - 1), 0));
            sum += float4(t.rgb * t.a, t.a) * weight;
            covered += t.a > 0.0 ? weight : 0.0;
        }
    }
    // Alpha only blends with a layer that is a second target. Without one the
    // 3D is opaque wherever it has any: its edge is where it covers half.
    if (sum.a <= 0.0 || ((constants.bldcnt & 0x3F00u) == 0u && covered < 0.5))
        return float4(0.0, 0.0, 0.0, 0.0);
    return float4(sum.rgb / sum.a, sum.a);
}
