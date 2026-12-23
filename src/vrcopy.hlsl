// vrcopy.hlsl - scale the game's presented picture into an OpenXR eye image (compiled by fxc in build.bat).
// One full-screen triangle per eye viewport. The source rectangle (normalised uv) selects the game's picture inside
// the back buffer. 4 bilinear taps a quarter destination texel apart (cheap supersampling when the eye image is smaller
// than the source). The back buffer holds sRGB-encoded values; with decode = 1 each tap is converted to LINEAR light,
// which is what the eye image (sRGB RTV encodes in hardware, float/UNORM are read as linear) must contain.
//
// Stereo (vrhook_st, st.y = 1): the game rendered ONE view (head centre). This eye = that camera moved by t metres
// along its own x axis. A picture point at view depth z moves by du = k / z (picture uv, k = -t / (tanL + tanR)).
// For each output pixel we march the source row in disparity space (like parallax occlusion mapping) from the largest
// possible shift (z = zmin) toward no shift; the first source sample that lands on/after this pixel is the visible
// surface. A crossing caused by a depth jump is a disoccluded (or occluded) edge: there the BACKGROUND side is taken,
// i.e. holes are filled by stretching the farther neighbour. The depth texture spans exactly the game picture.
cbuffer C : register(b0) {
    float4 srcRect;   // u0 v0 u1 v1 of the game picture inside the back buffer
    float4 p;         // x = decode sRGB, yz = tap offset (uv), w unused
    float4 st;        // x = k (picture uv per 1/metre), y = stereo on, z = A, w = B (device depth d -> z = B / (d - A))
    float4 st2;       // x = depth is linear view z (1) / device depth (0), y = zmin (m), z = march steps, w unused
}
Texture2D<float4> T : register(t0);
Texture2D<float> D : register(t1);
SamplerState S : register(s0);
struct VO { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VO VSMain(uint id : SV_VertexID) {
    VO o;
    float2 t = float2((id << 1) & 2, id & 2);   // (0,0) (2,0) (0,2)
    o.pos = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = lerp(srcRect.xy, srcRect.zw, t);
    return o;
}
float3 Lin(float3 c) {
    c = saturate(c);
    float3 lo = c / 12.92, hi = pow((c + 0.055) / 1.055, 2.4);
    return float3(c.r <= 0.04045 ? lo.r : hi.r, c.g <= 0.04045 ? lo.g : hi.g, c.b <= 0.04045 ? lo.b : hi.b);
}
float3 Tap(float2 uv) { float3 c = T.SampleLevel(S, uv, 0).rgb; return p.x > 0.5 ? Lin(c) : c; }

// shift (picture uv) of the source sample at picture (u, v)
float DispAt(float u, float v, float2 dim) {
    int2 ip = int2(clamp(u * dim.x, 0, dim.x - 1), clamp(v * dim.y, 0, dim.y - 1));
    float d = D.Load(int3(ip, 0));
    float z;
    if (st2.x > 0.5) z = d;
    else { float den = d - st.z; z = den > 1e-12 ? st.w / den : 1e9; }
    z = max(z, st2.y);
    return st.x / z;
}
// picture u of the source sample this eye sees at picture (pu, pv)
float WarpU(float pu, float pv) {
    float2 dim; D.GetDimensions(dim.x, dim.y);
    float sg = st.x >= 0 ? 1.0 : -1.0;
    float dmax = abs(st.x) / st2.y;
    int n = max(1, (int)st2.z);
    float stepU = dmax / n;
    float s0 = pu - sg * dmax;
    float d0 = DispAt(s0, pv, dim);
    float f0 = sg * (s0 + d0 - pu);   // <= 0 at the start (|d0| <= dmax)
    [loop] for (int i = 1; i <= n; ++i) {
        float s1 = pu - sg * dmax + sg * stepU * i;
        float d1 = DispAt(s1, pv, dim);
        float f1 = sg * (s1 + d1 - pu);
        if (f1 >= 0) {
            if (f1 - f0 > 3 * stepU) {
                // depth edge between s0 (far side) and s1 (near side): find the edge (bisection on the depth texels)
                float a = s0, b = s1, db = d1;
                [unroll] for (int j = 0; j < 8; ++j) {
                    float m = 0.5 * (a + b), dm = DispAt(m, pv, dim);
                    if (abs(dm - d1) < abs(dm - d0)) { b = m; db = dm; } else a = m;
                }
                // the near surface starts at b and is drawn from b + db on: does it cover this pixel?
                if (sg * (b + db - pu) <= 0) return pu - db;
                return a - sg * 1.5 / dim.x;   // disoccluded: stretch the background next to the edge (1.5 texels away: the 4 taps stay off the edge)
            }
            return lerp(s0, s1, f0 / (f0 - f1));
        }
        if (f1 - f0 < -3 * stepU) {
            // stepped off a nearer surface (s0) onto a farther one (s1): the near surface's END may cover this pixel
            // although no sample landed on it (thin objects, trailing edges)
            float a = s0, b = s1, da = d0;
            [unroll] for (int j = 0; j < 8; ++j) {
                float m = 0.5 * (a + b), dm = DispAt(m, pv, dim);
                if (abs(dm - d0) < abs(dm - d1)) { a = m; da = dm; } else b = m;
            }
            if (sg * (a + da - pu) >= 0) return pu - da;
        }
        s0 = s1; d0 = d1; f0 = f1;
    }
    return pu;
}
float4 PSMain(VO i) : SV_Target {
    float2 uv = i.uv;
    if (st.y > 0.5) {
        float w = srcRect.z - srcRect.x, h = srcRect.w - srcRect.y;
        float pu = (uv.x - srcRect.x) / w, pv = (uv.y - srcRect.y) / h;
        uv.x += (WarpU(pu, pv) - pu) * w;
    }
    float2 d = p.yz;
    float3 c = Tap(uv + float2(-d.x, -d.y)) + Tap(uv + float2(d.x, -d.y)) + Tap(uv + float2(-d.x, d.y)) + Tap(uv + float2(d.x, d.y));
    return float4(c * 0.25, 1);
}
