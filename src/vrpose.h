// vrpose.h - pose input channel between an external process (later: the OpenXR component) and vrhook.dll.
// Shared memory "Local\vrhook_pose_<pid of the game>", created by vrhook at start-up, 4096 bytes, this struct at offset 0.
// See docs\pose-api.md. All coordinates are CAMERA-LOCAL of the game's own cockpit eye, LEFT-HANDED:
//   +x right, +y up, +z forward, metres. Rotations are unit quaternions (x, y, z, w) applied to camera-local coordinates
//   with the usual (Hamilton) formula, so: yaw right = +angle about +y, look UP = -angle about +x, roll = about +z.
// Converting from OpenXR (right-handed, -z forward): position (x, y, -z); quaternion (-qx, -qy, qz, qw).
#pragma once
#include <cstdint>

#define VRPOSE_MAGIC 0x42505256u   // 'VRPB'
#define VRPOSE_VERSION 1u
enum VrPoseFlags : uint32_t {
    VRPOSE_ENABLE = 1u << 0,        // apply the head pose (vrhook also needs its own pose-channel mode switched on)
    VRPOSE_EYE_VALID = 1u << 1,     // eyeOffset/fovTan below are valid (used by the per-eye b2 rewrite)
};
#pragma pack(push, 8)
struct VrPoseBlock {
    uint32_t magic;                 // VRPOSE_MAGIC (written by vrhook)
    uint32_t version;               // VRPOSE_VERSION (written by vrhook)
    volatile uint32_t seqBegin;     // writer: set to an ODD value before writing, then to the new EVEN value after seqEnd
    uint32_t flags;                 // VrPoseFlags
    uint32_t eye;                   // eye being rendered now: 0 = centre/mono, 1 = left, 2 = right
    uint32_t reserved0;
    int64_t timestampQpc;           // writer's QueryPerformanceCounter at the write (informational)
    float headPos[3];               // head position relative to the cockpit eye, camera-local metres
    float pad0;
    float headQuat[4];              // head orientation relative to the cockpit eye (x, y, z, w); identity = (0, 0, 0, 1)
    float eyeOffset[2][3];          // [0] left, [1] right: eye position in the HEAD frame, metres (e.g. -0.032 / +0.032 x)
    float fovTan[2][4];             // [eye][left, right, up, down] tangents of the half angles, all POSITIVE numbers
    float nearZ, farZ;              // informational; the b2 rewrite keeps the game's own depth range
    volatile uint32_t seqEnd;       // writer: set to the new EVEN value after writing the payload
    uint32_t reserved[7];
};
#pragma pack(pop)
static_assert(sizeof(VrPoseBlock) <= 4096, "pose block must fit in one page");

// writer side (tear-free protocol): n = seqEnd; seqBegin = n + 1; barrier; payload; barrier; seqEnd = n + 2; seqBegin = n + 2.
// reader side: b1 = seqBegin; copy; e = seqEnd; b2 = seqBegin; the copy is good if b1 == e == b2 and the value is even.
