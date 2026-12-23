// vrcompose.hlsl - one eye of the submitted image (vrhook_st4): the game's picture (a slot: left|right halves, linear light
// through an sRGB view) remapped into the submitted fov, or the test pattern. See vrlayer.h.
cbuffer C : register(b0) {
    float4 outT;      // tangents L R U D of the output image
    float4 srcT;      // tangents L R U D of the picture
    float4 r0, r1, r2; // rows: output ray -> picture-camera ray; r0.w = tangent shift x, r1.w = source half (0/1)
    float4 clipT;     // xmin xmax ymin ymax (picture tangents)
    float4 w0, w1, w2; // rows: output ray -> world (reference) ray; .w = eye position (m, reference frame)
    float4 m;         // x = test pattern, y = label (0 none, 1 L, 2 R)
}
Texture2D<float4> T : register(t0);
SamplerState S : register(s0);
struct VO { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VO VSMain(uint id : SV_VertexID) {
    VO o; float2 t = float2((id << 1) & 2, id & 2);
    o.pos = float4(t * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = t; return o;
}
float Box(float2 p, float2 lo, float2 hi) { return all(p >= lo) && all(p <= hi) ? 1 : 0; }
float Seg(float2 p, float2 a, float2 b, float w) { float2 d = b - a; float t = saturate(dot(p - a, d) / dot(d, d)); return length(p - a - d * t) < w ? 1 : 0; }
float3 Pattern(float3 ray) {
    float3 d = normalize(float3(dot(w0.xyz, ray), dot(w1.xyz, ray), dot(w2.xyz, ray))), P = float3(w0.w, w1.w, w2.w);
    float az = degrees(atan2(d.x, -d.z)), el = degrees(asin(clamp(d.y, -1, 1)));
    float3 c = 0.015;
    float2 g = abs(frac(float2(az, el) / 10 + 0.5) - 0.5) * 10;     // grid lines every 10 degrees, at infinity
    if (min(g.x, g.y) < 0.12) c = float3(0.06, 0.12, 0.2);
    float2 a = abs(float2(az, el));
    if ((a.x < 0.18 && a.y < 3) || (a.y < 0.18 && a.x < 3)) c = 1;     // crosshair straight ahead, at infinity
    float2 q = float2(az, el);
    if (m.y > 0.5 && m.y < 1.5) {   // 'L', left of the crosshair, left eye only
        float2 p = q - float2(-8, 4); if (Seg(p, float2(0, 0), float2(0, 4), 0.35) + Seg(p, float2(0, 0), float2(2.2, 0), 0.35) > 0) c = float3(1, 0.1, 0.1);
    } else if (m.y > 1.5) {          // 'R', right of the crosshair, right eye only
        float2 p = q - float2(6, 4);
        if (Seg(p, float2(0, 0), float2(0, 4), 0.35) + Seg(p, float2(0, 4), float2(2, 4), 0.35) + Seg(p, float2(0, 2), float2(2, 2), 0.35) + Seg(p, float2(2, 2), float2(2, 4), 0.35) + Seg(p, float2(0.4, 2), float2(2.2, 0), 0.35) > 0) c = float3(0.1, 1, 0.1);
    }
    if (d.z < -0.01) {               // markers at known distances: cyan 2 m, yellow 0.6 m
        float3 h2 = P + d * ((-2.0 - P.z) / d.z); if (Box(h2.xy, float2(0.27, -0.38), float2(0.43, -0.22)) > 0) c = float3(0, 0.6, 0.7);
        float3 h1 = P + d * ((-0.6 - P.z) / d.z); if (Box(h1.xy, float2(-0.02, -0.14), float2(0.02, -0.10)) > 0) c = float3(0.9, 0.7, 0);
    }
    return c;
}
float4 PSMain(VO i) : SV_Target {
    float3 ray = float3(-outT.x + i.uv.x * (outT.x + outT.y), outT.z - i.uv.y * (outT.z + outT.w), -1);
    float3 d = float3(dot(r0.xyz, ray), dot(r1.xyz, ray), dot(r2.xyz, ray));
    float2 t = float2(d.x / -d.z + r0.w, d.y / -d.z);
    float2 uv = float2((t.x + srcT.x) / (srcT.x + srcT.y), (srcT.z - t.y) / (srcT.z + srcT.w));
    float2 dim; T.GetDimensions(dim.x, dim.y); dim.x *= 0.5;            // one half of the slot
    float2 dx = ddx(uv), dy = ddy(uv);
    if (m.x > 0.5) return float4(Pattern(ray), 1);
    if (d.z > -1e-6 || t.x < clipT.x || t.x > clipT.y || t.y < clipT.z || t.y > clipT.w) return float4(0, 0, 0, 1);
    bool mini = length(dx * dim) > 1.05 || length(dy * dim) > 1.05;     // 4 taps only when the picture is made smaller
    float3 c = 0; float2 hp = 0.5 / dim;
    [unroll] for (int k = 0; k < 4; ++k) {
        float2 o = mini ? dx * ((k & 1) ? 0.25 : -0.25) + dy * ((k & 2) ? 0.25 : -0.25) : float2(0, 0);
        float2 s = clamp(uv + o, hp, 1 - hp);                            // never across the seam into the other eye's half
        c += T.SampleLevel(S, float2((s.x + r1.w) * 0.5, s.y), 0).rgb;
    }
    return float4(c * 0.25, 1);
}
