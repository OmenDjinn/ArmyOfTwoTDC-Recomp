// camera_interp_hook.cpp - the drawn camera between simulation steps (ao2dc_camera_interp).
//
// With ao2dc_fps_target (frame_rate_hook.cpp) the game draws frames between its simulation steps,
// and the characters on them are sampled at the step time plus the time since (Ant animation,
// alpha * step). The camera object itself moves only on a step (ClientCameraManager postSimUpdate,
// sub_82FA25C8, once per step), so on its own the camera would hold still for the frames in
// between and jump on the next step.
//
// The render views are built every frame by sub_82F63188. sub_82F61C38 copies each player's
// fb::Camera into a 3728-byte view (a row-major 4x4 at +0: rows 0-2 the axes, row 3 the position);
// then, for each view, the loop at 0x82F632D0 keeps a copy of that pose at +0xDC0 and asks the
// game's own sub-step camera sampler, sub_82F61908, for the pose at the step time plus the time left
// over ([sim+0x250] with VisualFrameInterpolation). That sampler is what slow motion uses: it samples
// the player's Ant pose at that time and lets the active camera (vtbl[17]/[18], soldier cameras)
// derive its matrix from it. Only the view gets the result (setTransform sub_82E7BD90), so aiming
// and the rest of the game keep the step's pose. It is gated to TimeScale in (0, 1);
// Ao2dcCameraSampleGate lets it run at normal speed while frames are decoupled.
//
// Cutscene cameras need nothing: the game moves them every frame (measured: their pose changes on
// frames without a step). A camera the sampler cannot sample (it returns 0 although time is left
// over) that holds still between steps - seen on a frame without a step - gets its pose projected
// from the last two steps' poses by Ao2dcCameraView: the position along the line, the rotation along
// the arc (quaternion slerp), to the same time as the sampler (mode 2, in step with the characters)
// or one step behind (mode 3: never overshoots, but the characters run a step ahead of the camera).
// Nothing is projected across a cut: a switch to another camera, the view's own cut flag (+0xDB0),
// more than kMaxStepsBetween steps between the two poses, or a jump larger than kCutMetresPerStep /
// kCutRadiansPerStep per step. During a camera blend (manager +0x19C) the game's per-frame blended
// pose is drawn as it is.
//
// ao2dc_camera_trace writes every drawn pose to logs/camera_trace.csv (for smoothness checks).
//
// Base game only (the hooks are in config/ao4_main_functions.toml); frame_rate_hook.cpp turns the
// decoupled frames on and off.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/runtime.h>

#include "ao2dc_pch.h"

REXCVAR_DEFINE_INT32(ao2dc_camera_interp, 2, "Game",
                     "AO2DC: with ao2dc_fps_target, the camera of frames drawn between simulation "
                     "steps: 0 = the last step's pose (it moves only on a step), 1 = the game's own "
                     "sub-step sampler (soldier cameras), 2 = also the other cameras, projected from "
                     "the last two steps to the same time (default), 3 = those one step behind "
                     "instead (never overshoots)")
    .range(0, 3);

REXCVAR_DEFINE_BOOL(ao2dc_camera_trace, false, "Game",
                    "AO2DC diagnostic: write every drawn camera pose to logs/camera_trace.csv");

REXCVAR_DECLARE(bool, ao2dc_fps_stats);

// frame_rate_hook.cpp
bool Ao2dcDecoupledFrame();
uint32_t Ao2dcMainPacerAddress();

namespace {

constexpr uint32_t kSimLeftover = 592;    // float: seconds not yet stepped
constexpr uint32_t kPacerRate = 48;       // uint32 steps per second
constexpr uint32_t kPacerCounter = 52;    // uint32 step counter
constexpr uint32_t kViewCutFlag = 0xDB0;  // byte: the view starts a new camera history
// ClientCameraManager* per player (2), as sub_82F61C38 and sub_82F60010 read them. Base game.
constexpr uint32_t kCameraManagers = 0x8416E3B0u;
constexpr uint32_t kManagerActiveCamera = 0x144;
constexpr uint32_t kManagerBlending = 0x19C;  // byte
constexpr float kCutMetresPerStep = 2.0f;
constexpr double kCutRadiansPerStep = 0.7854;  // 45 degrees
constexpr uint32_t kMaxStepsBetween = 4;

struct Pose {
  float m[16];  // row-major; rows 0-2 axes, row 3 position
};

float LoadFloat(const uint8_t* p) {
  const uint32_t bits = rex::memory::load_and_swap<uint32_t>(const_cast<uint8_t*>(p));
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}

void StoreFloat(uint8_t* p, float f) {
  uint32_t bits;
  std::memcpy(&bits, &f, 4);
  rex::memory::store_and_swap<uint32_t>(p, bits);
}

Pose LoadPose(const uint8_t* p) {
  Pose pose;
  for (int i = 0; i < 16; ++i)
    pose.m[i] = LoadFloat(p + 4 * i);
  return pose;
}

void StorePose(uint8_t* p, const Pose& pose) {
  for (int i = 0; i < 16; ++i)
    StoreFloat(p + 4 * i, pose.m[i]);
}

uint32_t Load32(uint32_t guest_address) {
  return rex::memory::load_and_swap<uint32_t>(
      rex::Runtime::instance()->memory()->TranslateVirtual(guest_address));
}

struct Quat {
  double w, x, y, z;
};

// Rotation of the pose's rows 0-2 (each normalised; their lengths go to scale). False when the
// rows are not a proper rotation (degenerate or mirrored).
bool RotationOf(const Pose& pose, Quat& q, double scale[3]) {
  double r[3][3];
  for (int i = 0; i < 3; ++i) {
    const double len = std::sqrt(double(pose.m[4 * i]) * pose.m[4 * i] +
                                 double(pose.m[4 * i + 1]) * pose.m[4 * i + 1] +
                                 double(pose.m[4 * i + 2]) * pose.m[4 * i + 2]);
    if (!(len > 1e-4))
      return false;
    scale[i] = len;
    for (int j = 0; j < 3; ++j)
      r[i][j] = pose.m[4 * i + j] / len;
  }
  const double det = r[0][0] * (r[1][1] * r[2][2] - r[1][2] * r[2][1]) -
                     r[0][1] * (r[1][0] * r[2][2] - r[1][2] * r[2][0]) +
                     r[0][2] * (r[1][0] * r[2][1] - r[1][1] * r[2][0]);
  if (!(det > 0.5))
    return false;
  // Shoemake. The rows are taken as the matrix as they are; QuatToRows inverts exactly this, so
  // the convention does not matter for interpolating between two poses.
  const double trace = r[0][0] + r[1][1] + r[2][2];
  if (trace > 0.0) {
    const double s = std::sqrt(trace + 1.0) * 2.0;
    q = {0.25 * s, (r[2][1] - r[1][2]) / s, (r[0][2] - r[2][0]) / s, (r[1][0] - r[0][1]) / s};
  } else if (r[0][0] > r[1][1] && r[0][0] > r[2][2]) {
    const double s = std::sqrt(1.0 + r[0][0] - r[1][1] - r[2][2]) * 2.0;
    q = {(r[2][1] - r[1][2]) / s, 0.25 * s, (r[0][1] + r[1][0]) / s, (r[0][2] + r[2][0]) / s};
  } else if (r[1][1] > r[2][2]) {
    const double s = std::sqrt(1.0 + r[1][1] - r[0][0] - r[2][2]) * 2.0;
    q = {(r[0][2] - r[2][0]) / s, (r[0][1] + r[1][0]) / s, 0.25 * s, (r[1][2] + r[2][1]) / s};
  } else {
    const double s = std::sqrt(1.0 + r[2][2] - r[0][0] - r[1][1]) * 2.0;
    q = {(r[1][0] - r[0][1]) / s, (r[0][2] + r[2][0]) / s, (r[1][2] + r[2][1]) / s, 0.25 * s};
  }
  const double n = std::sqrt(q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z);
  q = {q.w / n, q.x / n, q.y / n, q.z / n};
  return true;
}

void QuatToRows(const Quat& q, const double scale[3], Pose& pose) {
  const double r[3][3] = {
      {1.0 - 2.0 * (q.y * q.y + q.z * q.z), 2.0 * (q.x * q.y - q.z * q.w),
       2.0 * (q.x * q.z + q.y * q.w)},
      {2.0 * (q.x * q.y + q.z * q.w), 1.0 - 2.0 * (q.x * q.x + q.z * q.z),
       2.0 * (q.y * q.z - q.x * q.w)},
      {2.0 * (q.x * q.z - q.y * q.w), 2.0 * (q.y * q.z + q.x * q.w),
       1.0 - 2.0 * (q.x * q.x + q.y * q.y)},
  };
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j)
      pose.m[4 * i + j] = float(r[i][j] * scale[i]);
}

double Dot(const Quat& a, const Quat& b) {
  return a.w * b.w + a.x * b.x + a.y * b.y + a.z * b.z;
}

// Angle of the rotation from a to b, radians.
double AngleBetween(const Quat& a, const Quat& b) {
  return 2.0 * std::acos(std::min(1.0, std::fabs(Dot(a, b))));
}

// Along the shorter arc from a (t = 0) to b (t = 1); t outside [0, 1] continues the arc.
Quat Slerp(const Quat& a, Quat b, double t) {
  double d = Dot(a, b);
  if (d < 0.0) {
    b = {-b.w, -b.x, -b.y, -b.z};
    d = -d;
  }
  Quat q;
  if (d > 0.9995) {
    q = {a.w + (b.w - a.w) * t, a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t,
         a.z + (b.z - a.z) * t};
  } else {
    const double theta = std::acos(d);
    const double s = std::sin(theta);
    const double wa = std::sin((1.0 - t) * theta) / s, wb = std::sin(t * theta) / s;
    q = {wa * a.w + wb * b.w, wa * a.x + wb * b.x, wa * a.y + wb * b.y, wa * a.z + wb * b.z};
  }
  const double n = std::sqrt(q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z);
  return {q.w / n, q.x / n, q.y / n, q.z / n};
}

// The pose at fraction f of the way from a to b (f > 1 continues past b).
bool Project(const Pose& a, const Pose& b, double f, Pose& out) {
  Quat qa, qb;
  double scale_a[3], scale_b[3];
  if (!RotationOf(a, qa, scale_a) || !RotationOf(b, qb, scale_b))
    return false;
  out = b;
  QuatToRows(Slerp(qa, qb, f), scale_b, out);
  for (int j = 12; j < 15; ++j)
    out.m[j] = float(a.m[j] + (double(b.m[j]) - a.m[j]) * f);
  return true;
}

// More movement between a and b than a camera makes in `steps` steps without a cut.
bool LooksLikeCut(const Pose& a, const Pose& b, uint32_t steps) {
  const double dx = double(b.m[12]) - a.m[12], dy = double(b.m[13]) - a.m[13],
               dz = double(b.m[14]) - a.m[14];
  if (std::sqrt(dx * dx + dy * dy + dz * dz) > double(kCutMetresPerStep) * steps)
    return true;
  Quat qa, qb;
  double sa[3], sb[3];
  if (!RotationOf(a, qa, sa) || !RotationOf(b, qb, sb))
    return true;
  return AngleBetween(qa, qb) > kCutRadiansPerStep * steps;
}

// The pose did not change (the view copies the camera's matrix as it is, so "the same" is exact
// up to float noise).
bool SamePose(const Pose& a, const Pose& b) {
  for (int i = 0; i < 16; ++i) {
    const float limit = 1e-5f * std::max(1.0f, std::fabs(a.m[i]));
    if (!(std::fabs(a.m[i] - b.m[i]) <= limit))
      return false;
  }
  return true;
}

struct ViewState {
  bool have_cur = false, have_prev = false;
  uint32_t counter = 0;  // pacer step counter when cur was taken
  uint32_t steps = 1;    // steps between prev and cur
  uint32_t camera = 0;   // active camera when cur was taken
  // Whether the camera holds still between steps (seen on a frame without a step): 1 yes, 0 no -
  // it is moved every frame (cutscene cameras are) and is drawn as it is - and -1 not known yet.
  int holds_still = -1;
  Pose cur{}, prev{};
};
ViewState g_views[2];  // main thread only (sub_82F63188 runs from Frame)

struct CameraStats {
  std::chrono::steady_clock::time_point start;
  bool started = false;
  uint32_t views = 0, sampled = 0, projected = 0, step_pose = 0, cuts = 0, blends = 0;
};
CameraStats g_stats;

FILE* TraceFile() {
  static FILE* file = nullptr;
  static bool tried = false;
  if (!tried) {
    tried = true;
    file = std::fopen("logs/camera_trace.csv", "w");
    if (file)
      std::fprintf(file,
                   "t_ms,view,counter,steps,alpha,sampled,projected,cut,blend,still,step_x,step_y,"
                   "step_z,x,y,z,r0x,r0y,r0z,r2x,r2y,r2z\n");
  }
  return file;
}

void Trace(uint32_t k, uint32_t counter, uint32_t steps, double alpha, bool sampled, bool projected,
           bool cut, bool blend, int holds_still, const Pose& step, const Pose& drawn) {
  FILE* file = TraceFile();
  if (!file)
    return;
  static const auto start = std::chrono::steady_clock::now();
  static uint32_t lines = 0;
  const double t_ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  std::fprintf(file,
               "%.3f,%u,%u,%u,%.4f,%d,%d,%d,%d,%d,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.5f,%.5f,%.5f,"
               "%.5f,%.5f,%.5f\n",
               t_ms, k, counter, steps, alpha, sampled, projected, cut, blend, holds_still, step.m[12],
               step.m[13], step.m[14], drawn.m[12], drawn.m[13], drawn.m[14], drawn.m[0],
               drawn.m[1], drawn.m[2], drawn.m[8], drawn.m[9], drawn.m[10]);
  if (++lines % 240 == 0)
    std::fflush(file);
}

void CountStats(bool sampled, bool projected, bool cut, bool blend) {
  if (!REXCVAR_GET(ao2dc_fps_stats))
    return;
  using Clock = std::chrono::steady_clock;
  const auto now = Clock::now();
  CameraStats& st = g_stats;
  if (!st.started) {
    st = {};
    st.start = now;
    st.started = true;
  }
  st.views++;
  st.sampled += sampled;
  st.projected += projected;
  st.step_pose += !sampled && !projected;
  st.cuts += cut;
  st.blends += blend;
  const double wall = std::chrono::duration<double>(now - st.start).count();
  if (wall >= 1.0) {
    REXLOG_INFO("Camera: {:.1f} views/s - game sampler {}, projected {}, step pose {} (cuts {}, "
                "blending {})",
                st.views / wall, st.sampled, st.projected, st.step_pose, st.cuts, st.blends);
    st = {};
    st.start = now;
    st.started = true;
  }
}

}  // namespace

// sub_82F61908 (the sub-step camera sampler) at 0x82F619C4, `bge cr6,0x82f61acc`: it returns 0 when
// TimeScale >= 1 (it is meant for slow motion). True continues at 0x82F619C8 as in slow motion; the
// TimeScale <= 0 test before it (pause) still applies.
bool Ao2dcCameraSampleGate() {
  return Ao2dcDecoupledFrame() && REXCVAR_GET(ao2dc_camera_interp) >= 1;
}

// sub_82F63188 (render views) at 0x82F63304, right after `bl 0x82f61908`: r3 = the sampler's result
// (non-zero: the matrix at r1+112 is the view's pose), r29 = view k (the step's pose at +0), r30 = k,
// r24 = sim (time left over at +0x250), r1 = the stack. A non-zero r3 makes the caller set the view's
// transform from r1+112 (sub_82E7BD90).
void Ao2dcCameraView(PPCRegister& r3, PPCRegister& r29, PPCRegister& r30, PPCRegister& r24,
                     PPCRegister& r1) {
  const uint32_t k = r30.u32;
  if (k >= 2 || !r29.u32)
    return;
  ViewState& vs = g_views[k];
  if (!Ao2dcDecoupledFrame()) {
    vs = {};
    return;
  }
  const uint32_t pacer_address = Ao2dcMainPacerAddress();
  if (!pacer_address || !r24.u32)
    return;
  auto* memory = rex::Runtime::instance()->memory();
  uint8_t* view = memory->TranslateVirtual(r29.u32);
  uint8_t* out = memory->TranslateVirtual(r1.u32 + 112);
  uint8_t* pacer = memory->TranslateVirtual(pacer_address);
  const uint32_t rate = rex::memory::load_and_swap<uint32_t>(pacer + kPacerRate);
  const uint32_t counter = rex::memory::load_and_swap<uint32_t>(pacer + kPacerCounter);
  if (!rate)
    return;
  const double leftover = LoadFloat(memory->TranslateVirtual(r24.u32 + kSimLeftover));
  const double alpha = std::clamp(leftover * rate, 0.0, 1.0);
  const Pose step = LoadPose(view);
  const uint32_t manager = Load32(kCameraManagers + 4 * k);
  const uint32_t camera = manager ? Load32(manager + kManagerActiveCamera) : 0;
  const bool blend = manager && memory->TranslateVirtual(manager)[kManagerBlending] != 0;
  const bool view_cut = view[kViewCutFlag] != 0;

  // At most this many steps run in a frame (GameTimeSettings.ClampTicks, settings at pacer+44): a
  // longer gap is a hitch whose missing steps were dropped, so the counter overstates the motion.
  const uint32_t settings = Load32(pacer_address + 44);
  const int32_t clamp = settings ? int32_t(Load32(settings + 40)) : 0;

  // A step has run since the pose held as current: that pose becomes the previous one.
  bool cut = false;
  if (!vs.have_cur || counter != vs.counter) {
    const uint32_t steps = vs.have_cur ? counter - vs.counter : 0;
    if (camera != vs.camera)
      vs.holds_still = -1;
    vs.prev = vs.cur;
    vs.have_prev = vs.have_cur && steps >= 1 && steps <= kMaxStepsBetween &&
                   (clamp <= 0 || steps <= uint32_t(clamp)) && camera == vs.camera && !view_cut;
    vs.steps = steps >= 1 ? steps : 1;
    vs.cur = step;
    vs.counter = counter;
    vs.camera = camera;
    if (vs.have_prev && LooksLikeCut(vs.prev, vs.cur, vs.steps))
      vs.have_prev = false;
    cut = vs.have_cur && !vs.have_prev;
    vs.have_cur = true;
  } else if (camera == vs.camera) {
    // A frame without a step: a camera that moved anyway is updated every frame by the game.
    vs.holds_still = SamePose(step, vs.cur) ? 1 : 0;
  } else {
    // Another camera without a step: nothing known about it yet.
    vs.have_prev = false;
    vs.holds_still = -1;
    vs.cur = step;
    vs.camera = camera;
    cut = true;
  }

  const bool sampled = (r3.u32 & 0xFF) != 0;
  bool projected = false;
  const int32_t mode = REXCVAR_GET(ao2dc_camera_interp);
  if (!sampled && mode >= 2 && camera == vs.camera && vs.have_prev && vs.holds_still == 1 &&
      !blend && !view_cut && (leftover > 1e-6 || mode == 3)) {
    const double f = mode == 2 ? 1.0 + alpha / vs.steps : (vs.steps - 1.0 + alpha) / vs.steps;
    Pose pose;
    if (Project(vs.prev, vs.cur, f, pose)) {
      StorePose(out, pose);
      r3.u64 = 1;
      projected = true;
    }
  }

  CountStats(sampled, projected, cut, blend);
  if (REXCVAR_GET(ao2dc_camera_trace))
    Trace(k, counter, vs.steps, alpha, sampled, projected, cut, blend, vs.holds_still, step,
          sampled || projected ? LoadPose(out) : step);
}
