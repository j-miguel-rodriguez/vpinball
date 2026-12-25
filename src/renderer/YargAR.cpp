// license:GPLv3+
// YARG + VPX integration: AR show mode, see YargAR.h.

#include "core/stdafx.h"
#include "YargAR.h"

#if defined(__LIBVPINBALL__) && defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if defined(__LIBVPINBALL__) && defined(__APPLE__) && TARGET_OS_IOS

#include "audio/AudioPlayer.h"
#include "parts/Sound.h"
#include "core/ScriptInterpreter.h"
#include "core/player.h"
#include "parts/bumper.h"
#include "parts/flipper.h"
#include "parts/hittarget.h"
#include "parts/light.h"
#include "parts/pintable.h"
#include "renderer/RenderCommand.h"
#include "renderer/Renderer.h"
#include "renderer/RenderDevice.h"
#include "renderer/Shader.h"
#include "renderer/MeshBuffer.h"
#include "renderer/VertexBuffer.h"
#include "renderer/IndexBuffer.h"
#include "core/VPXPluginAPIImpl.h"
#include "lib/src/VPinballLib.h"
#include "lib/src/YargARView.h"

namespace YargAR
{

enum Demo { DEMO_IDLE, DEMO_WAVE, DEMO_CHASE, DEMO_BEAT, DEMO_COILS, DEMO_ALL, DEMO_COUNT };
static constexpr const char* kDemoNames[DEMO_COUNT] = { "Idle", "Color wave", "Cabinet chase", "Beat pulse", "Coil test", "Everything" };

static constexpr float kVpuToMeters = (float)(0.0254 * 1.0625 / 50.);
static constexpr float kBeatsPerSecond = 2.f; // 120 BPM

static bool s_active = false;
static bool s_wantActive = false;
static bool s_play = false; // Play mode: the game as usual (ball, touch zones, displays), seen in the room
static int s_demo = DEMO_IDLE;
static bool s_lightsOn = true, s_soundOn = true, s_coilsOn = true, s_cabinetOn = true;
static bool s_lightReflections = false; // Set when the phone does not keep up, until the table is closed
static int s_frames = 0, s_slowPeriods = 0;
static double s_statsStart = 0., s_lastFrame = 0., s_worstFrame = 0.;
static Matrix3D s_cabView = Matrix3D::MatrixIdentity();

bool IsActive() { return s_active; }
bool HidesGame() { return s_active && !s_play; }
bool HasLightReflections() { return s_active && s_lightReflections; }
const Matrix3D& GetCabinetView() { return s_cabView; }

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Show controller

struct SavedLight
{
   Light* light;
   COLORREF color, color2;
   float u, v; // Position on the playfield: 0..1 left to right, 0..1 player to back
};
static vector<SavedLight> s_lights;
static vector<HitTarget*> s_droppedTargets;
static bool s_lightsLocked = false;
static double s_demoStart = 0.;
static int s_lastStep = -1;
static int s_activeSol = 0;
static bool s_scriptReady = false;

static double Now() { return (double)usec() * 1e-6; }

static vec3 Hue(float h, float level)
{
   h = (h - floorf(h)) * 6.f;
   const float r = clamp(fabsf(h - 3.f) - 1.f, 0.f, 1.f);
   const float g = clamp(2.f - fabsf(h - 2.f), 0.f, 1.f);
   const float b = clamp(2.f - fabsf(h - 4.f), 0.f, 1.f);
   return vec3(r * level, g * level, b * level);
}

static COLORREF ToColor(const vec3& c)
{
   return RGB((int)(clamp(c.x, 0.f, 1.f) * 255.f), (int)(clamp(c.y, 0.f, 1.f) * 255.f), (int)(clamp(c.z, 0.f, 1.f) * 255.f));
}

static float BeatEnvelope(const float t) { const float b = t * kBeatsPerSecond; return expf(-5.f * (b - floorf(b))); }

// Same locking as VPX's own light sequencer: while locked, scripts and ROM keep updating the state behind it
static void ReleaseLights()
{
   if (!s_lightsLocked)
      return;
   s_lightsLocked = false;
   for (const SavedLight& l : s_lights)
   {
      l.light->m_d.m_color = l.color;
      l.light->m_d.m_color2 = l.color2;
      float state;
      l.light->get_State(&state);
      l.light->m_lockedByLS = false;
      l.light->put_State(state);
   }
}

static void PlayTableSound(const std::initializer_list<const char*>& names, const float volume)
{
   if (!s_soundOn || !g_pplayer->m_audioPlayer)
      return;
   for (const char* const name : names)
      for (VPX::Sound* const sound : g_pplayer->m_ptable->m_vsound)
         if (StrFindNoCase(sound->GetName(), string(name)) != string::npos)
         {
            g_pplayer->m_audioPlayer->PlaySound(sound, volume, 0.f, 0, 0.f, 0.f, 0, false, true, g_pplayer->m_ptable->m_TableSoundVolume);
            return;
         }
}

// Asks the YARG plugin's switch Moog voice for a note (step of its scale)
static void PlayMoogStep(int step)
{
   if (!s_soundOn)
      return;
   const unsigned int msgId = g_pplayer->m_pluginAPI.GetMsgID(VPXPI_NAMESPACE, "OnShowNote:1");
   g_pplayer->m_pluginAPI.BroadcastVPXMsg(msgId, &step);
   g_pplayer->m_pluginAPI.ReleaseMsgID(msgId);
}

// ROM tables: runs the table script's own handler for a solenoid, so its toys move, flash and sound as in play. Coils
// that would feed or kick a ball are skipped. A no-op on tables without solenoid callbacks.
static void FireRomSolenoid(const int sol, const bool on)
{
   if (!g_pplayer->m_scriptInterpreter)
      return;
   if (!s_scriptReady)
   {
      s_scriptReady = true;
      g_pplayer->m_scriptInterpreter->Evaluate("Sub YargARFireSol(aNo, aOn)\n"
         "On Error Resume Next\n"
         "Dim cb, w\n"
         "cb = \"\"\n"
         "cb = LCase(CStr(SolCallback(aNo)))\n"
         "If cb = \"\" Then Exit Sub\n"
         "For Each w In Array(\"trough\", \"release\", \"plunge\", \"autofire\", \"launch\", \"outhole\", \"kick\", \"vuk\", \"lock\", \"ball\", \"exit\", \"eject\", \"popper\", \"scoop\", \"solout\", \"solin\", \"flip\", \"nudge\", \"gameon\")\n"
         "If InStr(cb, w) > 0 Then Exit Sub\n"
         "Next\n"
         "vpmDoSolCallback aNo, aOn\n"
         "End Sub\n"s, false);
   }
   // Called through the script's dispatch, not Evaluate: the script engine keeps every evaluated snippet until the
   // table is closed, so evaluating at each coil step would leak.
   IDispatch* disp = nullptr;
   g_pplayer->m_scriptInterpreter->GetScriptDispatch(&disp);
   if (disp == nullptr)
      return;
   WCHAR name[] = L"YargARFireSol";
   LPOLESTR names = name;
   DISPID dispid;
   if (SUCCEEDED(disp->GetIDsOfNames(IID_NULL, &names, 1, 0, &dispid)))
   {
      VARIANT args[2]; // In reverse order
      VariantInit(&args[0]);
      VariantInit(&args[1]);
      V_VT(&args[0]) = VT_BOOL;
      V_BOOL(&args[0]) = on ? VARIANT_TRUE : VARIANT_FALSE;
      V_VT(&args[1]) = VT_I4;
      V_I4(&args[1]) = sol;
      DISPPARAMS params = { args, nullptr, 2, 0 };
      disp->Invoke(dispid, IID_NULL, 0, DISPATCH_METHOD, &params, nullptr, nullptr, nullptr);
   }
   disp->Release();
}

static void MoveFlippers(const bool up, const int side) // side: 0 left, 1 right, 2 both
{
   const float mid = 0.5f * (g_pplayer->m_ptable->m_left + g_pplayer->m_ptable->m_right);
   for (IEditable* const part : g_pplayer->m_ptable->GetParts())
      if (part->GetItemType() == eItemFlipper)
      {
         Flipper* const flipper = static_cast<Flipper*>(part);
         if (side != 2 && (flipper->m_d.m_Center.x < mid ? 0 : 1) != side)
            continue;
         if (up)
            flipper->RotateToEnd();
         else
            flipper->RotateToStart();
      }
}

static void FireBumper(const int index)
{
   int count = 0;
   for (IEditable* const part : g_pplayer->m_ptable->GetParts())
      count += part->GetItemType() == eItemBumper ? 1 : 0;
   if (count == 0)
      return;
   int i = 0;
   for (IEditable* const part : g_pplayer->m_ptable->GetParts())
      if (part->GetItemType() == eItemBumper && i++ == index % count)
         static_cast<Bumper*>(part)->PlayHit();
}

static void DropTargets(const bool drop)
{
   if (drop)
   {
      for (IEditable* const part : g_pplayer->m_ptable->GetParts())
         if (part->GetItemType() == eItemHitTarget)
         {
            HitTarget* const target = static_cast<HitTarget*>(part);
            if ((target->m_d.m_targetType == DropTargetBeveled || target->m_d.m_targetType == DropTargetFlatSimple || target->m_d.m_targetType == DropTargetSimple) && !target->m_d.m_isDropped)
            {
               target->put_IsDropped(VARIANT_TRUE);
               s_droppedTargets.push_back(target);
            }
         }
   }
   else
   {
      for (HitTarget* const target : s_droppedTargets)
         target->put_IsDropped(VARIANT_FALSE);
      s_droppedTargets.clear();
   }
}

static void RestCoils()
{
   if (s_activeSol > 0)
      FireRomSolenoid(s_activeSol, false);
   s_activeSol = 0;
   DropTargets(false);
   MoveFlippers(false, 2);
}

// One coil event. Sequence of 8 steps, the ROM solenoids advancing one by one behind it.
static void CoilStep(const int step)
{
   static constexpr int kMaxSolenoid = 28;
   if (s_activeSol > 0)
      FireRomSolenoid(s_activeSol, false);
   s_activeSol = 1 + step % kMaxSolenoid;
   FireRomSolenoid(s_activeSol, true);
   switch (step % 8)
   {
   case 0: MoveFlippers(true, 0); PlayTableSound({ "flipperup", "flipper_up", "fx_flipper", "flip" }, 0.8f); break;
   case 1: MoveFlippers(false, 0); FireBumper(step / 8 * 3); PlayTableSound({ "bumper" }, 0.8f); break;
   case 2: MoveFlippers(true, 1); PlayTableSound({ "flipperup", "flipper_up", "fx_flipper", "flip" }, 0.8f); break;
   case 3: MoveFlippers(false, 1); FireBumper(step / 8 * 3 + 1); PlayTableSound({ "bumper" }, 0.8f); break;
   case 4: DropTargets(true); PlayTableSound({ "droptarget", "drop_target", "target" }, 0.8f); break;
   case 5: FireBumper(step / 8 * 3 + 2); PlayTableSound({ "bumper" }, 0.8f); break;
   case 6: DropTargets(false); PlayTableSound({ "resetdrop", "dropreset", "drop" }, 0.8f); break;
   case 7: PlayTableSound({ "knocker", "knock", "solenoid" }, 0.8f); break;
   }
}

static void SetDemo(const int demo)
{
   RestCoils();
   s_demo = ((demo % DEMO_COUNT) + DEMO_COUNT) % DEMO_COUNT;
   s_demoStart = Now();
   s_lastStep = -1;
   if (s_demo == DEMO_IDLE)
      ReleaseLights();
}

static void StartShow()
{
   PinTable* const table = g_pplayer->m_ptable;
   s_lights.clear();
   s_droppedTargets.clear();
   for (IEditable* const part : table->GetParts())
      if (part->GetItemType() == eItemLight && !part->m_desktopBackdrop)
      {
         Light* const light = static_cast<Light*>(part);
         s_lights.push_back({ light, light->m_d.m_color, light->m_d.m_color2, //
            (light->m_d.m_vCenter.x - table->m_left) / (table->m_right - table->m_left), //
            1.f - (light->m_d.m_vCenter.y - table->m_top) / (table->m_bottom - table->m_top) });
      }
   SetDemo(DEMO_IDLE);
   PLOGI << "[ar] show mode started, " << s_lights.size() << " table lights";
}

static void StopShow()
{
   SetDemo(DEMO_IDLE);
   s_lights.clear();
}

// Level (0..1) and color of a light at (u, v) of the playfield
static float LightLevel(const float t, const float u, const float v, vec3& color)
{
   switch (s_demo)
   {
   case DEMO_WAVE: // A rainbow rolling from the player to the backbox
      color = Hue(v * 0.8f - t * 0.25f, 1.f);
      return 0.25f + 0.75f * powf(0.5f + 0.5f * cosf((float)(2. * M_PI) * (v * 1.5f - t * 0.6f)), 2.f);
   case DEMO_CHASE: // A beam turning around the playfield center
   {
      const float angle = atan2f(v - 0.5f, (u - 0.5f) * 0.5f) / (float)(2. * M_PI);
      const float d = angle - t * 0.5f;
      color = Hue(0.55f + 0.2f * sinf(t * 0.5f), 1.f);
      return powf(1.f - (d - floorf(d)), 4.f);
   }
   case DEMO_BEAT: // Bands flash on the beat, a new color each beat
      color = Hue(floorf(t * kBeatsPerSecond) * 0.13f, 1.f);
      return BeatEnvelope(t - 0.15f * v);
   case DEMO_COILS: // The table answers the coils: a short white flash moving with each step
   {
      const float target = (float)((s_lastStep < 0 ? 0 : s_lastStep) % 8) / 7.f;
      color = vec3(1.f, 0.9f, 0.7f);
      return clamp(1.f - 4.f * fabsf(v - target), 0.f, 1.f);
   }
   case DEMO_ALL:
      color = Hue(v * 0.5f + u * 0.3f - t * 0.4f, 1.f);
      return clamp(BeatEnvelope(t) + 0.6f * powf(0.5f + 0.5f * sinf((float)(2. * M_PI) * (u + v * 2.f - t)), 4.f), 0.f, 1.f);
   default: color = vec3(1.f, 0.7f, 0.4f); return 0.f;
   }
}

static void UpdateShow()
{
   if (s_play)
      return; // The game owns the lights and the coils

   const float t = (float)(Now() - s_demoStart);

   // Lights
   if (s_demo != DEMO_IDLE && s_lightsOn)
   {
      s_lightsLocked = true;
      for (const SavedLight& l : s_lights)
      {
         vec3 color;
         const float level = LightLevel(t, l.u, l.v, color);
         l.light->m_lockedByLS = true;
         l.light->setInPlayState(clamp(level, 0.f, 1.f));
         if (s_demo != DEMO_COILS) // Previews multicolor inserts: the real ones are single color
         {
            l.light->m_d.m_color = ToColor(color);
            l.light->m_d.m_color2 = ToColor(vec3(0.5f + 0.5f * color.x, 0.5f + 0.5f * color.y, 0.5f + 0.5f * color.z));
         }
      }
   }
   else
      ReleaseLights();

   // Sounds and coils, on half beats
   const int step = (int)(t * kBeatsPerSecond * 2.f);
   if (step == s_lastStep)
      return;
   s_lastStep = step;
   switch (s_demo)
   {
   case DEMO_WAVE: PlayMoogStep(step % 10); break;
   case DEMO_CHASE: PlayMoogStep((step * 3) % 10); break;
   case DEMO_BEAT:
      if ((step & 1) == 0)
      {
         PlayMoogStep((step / 2) % 4 == 0 ? 0 : 2);
         if (s_coilsOn)
            FireBumper(step / 2);
      }
      break;
   case DEMO_COILS:
      if (s_coilsOn)
         CoilStep(step);
      break;
   case DEMO_ALL:
      PlayMoogStep((step * 7) % 15);
      if (s_coilsOn)
         CoilStep(step);
      break;
   default: break;
   }
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Generic cabinet: plain boards with placeholder colors, and LED strips. Cabinet space: table x/y, z up from the floor.

struct Board { unsigned int start, count; COLORREF color; bool metal; };
struct Led { unsigned int start, count; Vertex3Ds pos; float path; }; // path: 0..1 around the cabinet
static std::shared_ptr<MeshBuffer> s_cabinetMesh;
static vector<Board> s_boards;
static vector<Led> s_leds;
static unsigned int s_backglassStart = 0, s_backglassCount = 0;
static unsigned int s_scoreStart = 0, s_scoreCount = 0;
static Vertex3Ds s_scorePos; // Top left corner, seen from the player
static float s_scoreWidth = 0.f, s_scoreHeight = 0.f;
static Vertex3Ds s_backglassPos;

// Box whose bottom and top heights may differ between its back (y0) and front (y1)
static void AddBox(vector<Vertex3D_NoTex2>& verts, vector<unsigned int>& indices, const float x0, const float x1, const float y0, const float y1, const float back0, const float front0, const float back1, const float front1)
{
   const Vertex3Ds p[8] = { { x0, y0, back0 }, { x1, y0, back0 }, { x1, y1, front0 }, { x0, y1, front0 }, { x0, y0, back1 }, { x1, y0, back1 }, { x1, y1, front1 }, { x0, y1, front1 } };
   static constexpr int faces[6][4] = { { 0, 1, 2, 3 }, { 4, 5, 6, 7 }, { 0, 1, 5, 4 }, { 3, 2, 6, 7 }, { 0, 3, 7, 4 }, { 1, 2, 6, 5 } };
   static constexpr float normals[6][3] = { { 0.f, 0.f, -1.f }, { 0.f, 0.f, 1.f }, { 0.f, -1.f, 0.f }, { 0.f, 1.f, 0.f }, { -1.f, 0.f, 0.f }, { 1.f, 0.f, 0.f } };
   for (int f = 0; f < 6; f++)
   {
      const unsigned int base = (unsigned int)verts.size();
      for (int i = 0; i < 4; i++)
      {
         Vertex3D_NoTex2 v = {};
         v.x = p[faces[f][i]].x;
         v.y = p[faces[f][i]].y;
         v.z = p[faces[f][i]].z;
         v.nx = normals[f][0];
         v.ny = normals[f][1];
         v.nz = normals[f][2];
         v.tu = (i == 1 || i == 2) ? 1.f : 0.f;
         v.tv = i >= 2 ? 1.f : 0.f;
         verts.push_back(v);
      }
      for (const unsigned int i : { 0u, 1u, 2u, 0u, 2u, 3u })
         indices.push_back(base + i);
   }
}

static void BuildCabinet(Renderer* const renderer)
{
   const PinTable* const table = g_pplayer->m_ptable;
   constexpr float M = 1.f / kVpuToMeters; // One meter
   vector<Vertex3D_NoTex2> verts;
   vector<unsigned int> indices;
   s_boards.clear();
   s_leds.clear();

   const float wall = 0.019f * M;
   const float xl = table->m_left - 0.01f * M, xr = table->m_right + 0.01f * M;
   const float y1 = table->m_bottom + 0.05f * M, y0 = table->m_top - 0.05f * M; // Front (player) and back
   const float rise = tanf(ANGTORAD(table->GetPlayfieldSlope()));
   const float frontTop = table->m_groundToLockbarHeight;
   const float backTop = frontTop + (y1 - y0) * rise + 0.03f * M;
   const float bottom = max(0.2f * M, frontTop - 0.41f * M);
   const auto topAt = [&](const float y) { return frontTop + (y1 - y) / (y1 - y0) * (backTop - frontTop); };

   constexpr COLORREF body = RGB(16, 18, 28), trim = RGB(120, 122, 128), panel = RGB(8, 8, 10);
   const auto board = [&](const float bx0, const float bx1, const float by0, const float by1, const float z0b, const float z0f, const float z1b, const float z1f, const COLORREF color, const bool metal)
   {
      const unsigned int start = (unsigned int)indices.size();
      AddBox(verts, indices, bx0, bx1, by0, by1, z0b, z0f, z1b, z1f);
      s_boards.push_back({ start, (unsigned int)indices.size() - start, color, metal });
   };
   board(xl - wall, xl, y0, y1, bottom, bottom, backTop, frontTop, body, false); // Sides
   board(xr, xr + wall, y0, y1, bottom, bottom, backTop, frontTop, body, false);
   board(xl, xr, y1 - wall, y1, bottom, bottom, topAt(y1 - wall), frontTop, body, false); // Front
   board(xl, xr, y0, y0 + wall, bottom, bottom, backTop, topAt(y0 + wall), body, false); // Back
   board(xl, xr, y0 + wall, y1 - wall, bottom, bottom, bottom + wall, bottom + wall, body, false); // Floor
   board(xl - wall, xr + wall, y1 - 0.055f * M, y1 + 0.005f * M, frontTop, frontTop, frontTop + 0.012f * M, frontTop + 0.012f * M, trim, true); // Lockdown bar
   const float leg = 0.045f * M;
   for (const float ly : { y0 - 0.5f * leg, y1 - 0.5f * leg }) // Legs
   {
      board(xl - wall - 0.5f * leg, xl - wall + 0.5f * leg, ly, ly + leg, 0.f, 0.f, bottom + 0.2f * M, bottom + 0.2f * M, trim, true);
      board(xr + wall - 0.5f * leg, xr + wall + 0.5f * leg, ly, ly + leg, 0.f, 0.f, bottom + 0.2f * M, bottom + 0.2f * M, trim, true);
   }
   const float cx = 0.5f * (xl + xr), bbw = 0.5f * max(0.72f * M, xr - xl + 2.f * wall);
   const float bbBack = y0 - 0.02f * M, bbFront = y0 + 0.22f * M, bb0 = backTop + 0.01f * M, bb1 = bb0 + 0.72f * M;
   board(cx - bbw, cx + bbw, bbBack, bbFront, bb0, bb0, bb1, bb1, body, false); // Backbox
   board(cx - bbw + 0.03f * M, cx + bbw - 0.03f * M, bbFront, bbFront + 0.006f * M, bb0 + 0.03f * M, bb0 + 0.03f * M, bb0 + 0.19f * M, bb0 + 0.19f * M, panel, false); // Speaker panel
   s_backglassStart = (unsigned int)indices.size();
   AddBox(verts, indices, cx - bbw + 0.03f * M, cx + bbw - 0.03f * M, bbFront, bbFront + 0.004f * M, bb0 + 0.21f * M, bb0 + 0.21f * M, bb1 - 0.03f * M, bb1 - 0.03f * M);
   s_backglassCount = (unsigned int)indices.size() - s_backglassStart;
   s_backglassPos = Vertex3Ds(cx, bbFront, 0.5f * (bb0 + bb1));

   // Score display, 4:1 like a dot matrix, in the speaker panel
   s_scoreWidth = 0.56f * M;
   s_scoreHeight = 0.25f * s_scoreWidth;
   const float scoreY = bbFront + 0.006f * M, scoreZ = bb0 + 0.11f * M;
   s_scoreStart = (unsigned int)indices.size();
   AddBox(verts, indices, cx - 0.5f * s_scoreWidth, cx + 0.5f * s_scoreWidth, scoreY, scoreY + 0.002f * M, scoreZ - 0.5f * s_scoreHeight, scoreZ - 0.5f * s_scoreHeight, scoreZ + 0.5f * s_scoreHeight, scoreZ + 0.5f * s_scoreHeight);
   s_scoreCount = (unsigned int)indices.size() - s_scoreStart;
   s_scorePos = Vertex3Ds(cx - 0.5f * s_scoreWidth, scoreY + 0.006f * M, scoreZ + 0.5f * s_scoreHeight);

   // LED strips: short segments along lines
   const float r = 0.005f * M;
   const auto strip = [&](const Vertex3Ds& a, const Vertex3Ds& b, const int n, const float path0, const float path1)
   {
      for (int i = 0; i < n; i++)
      {
         const float f0 = ((float)i + 0.08f) / (float)n, f1 = ((float)i + 0.92f) / (float)n, fm = 0.5f * (f0 + f1);
         const Vertex3Ds pa(lerp(a.x, b.x, f0), lerp(a.y, b.y, f0), lerp(a.z, b.z, f0)), pb(lerp(a.x, b.x, f1), lerp(a.y, b.y, f1), lerp(a.z, b.z, f1));
         const Vertex3Ds& back = pa.y <= pb.y ? pa : pb;
         const Vertex3Ds& front = pa.y <= pb.y ? pb : pa;
         const bool vertical = fabsf(a.y - b.y) < 1.f && fabsf(a.x - b.x) < 1.f;
         const unsigned int start = (unsigned int)indices.size();
         if (vertical)
            AddBox(verts, indices, a.x - r, a.x + r, a.y - r, a.y + r, min(pa.z, pb.z), min(pa.z, pb.z), max(pa.z, pb.z), max(pa.z, pb.z));
         else
            AddBox(verts, indices, min(pa.x, pb.x) - r, max(pa.x, pb.x) + r, back.y - r, front.y + r, back.z - r, front.z - r, back.z + r, front.z + r);
         s_leds.push_back({ start, (unsigned int)indices.size() - start, Vertex3Ds(lerp(a.x, b.x, fm), lerp(a.y, b.y, fm), lerp(a.z, b.z, fm)), lerp(path0, path1, fm) });
      }
   };
   const float lx = xl - wall - r, rx = xr + wall + r, lb = bottom - r, ff = y1 + r;
   strip(Vertex3Ds(lx, y0, lb), Vertex3Ds(lx, ff, lb), 14, 0.f, 0.4f); // Under-cabinet: left, front, right
   strip(Vertex3Ds(lx, ff, lb), Vertex3Ds(rx, ff, lb), 6, 0.4f, 0.6f);
   strip(Vertex3Ds(rx, ff, lb), Vertex3Ds(rx, y0, lb), 14, 0.6f, 1.f);
   strip(Vertex3Ds(lx, y0 + 0.25f * M, topAt(y0 + 0.25f * M) - 0.02f * M), Vertex3Ds(lx, y1 - 0.06f * M, topAt(y1 - 0.06f * M) - 0.02f * M), 12, 0.f, 0.4f); // Rails
   strip(Vertex3Ds(rx, y1 - 0.06f * M, topAt(y1 - 0.06f * M) - 0.02f * M), Vertex3Ds(rx, y0 + 0.25f * M, topAt(y0 + 0.25f * M) - 0.02f * M), 12, 0.6f, 1.f);
   const float bx0 = cx - bbw + r, bx1 = cx + bbw - r, by = bbFront + r;
   strip(Vertex3Ds(bx0, by, bb0), Vertex3Ds(bx0, by, bb1), 8, 0.f, 0.35f); // Backbox frame
   strip(Vertex3Ds(bx0, by, bb1), Vertex3Ds(bx1, by, bb1), 8, 0.35f, 0.65f);
   strip(Vertex3Ds(bx1, by, bb1), Vertex3Ds(bx1, by, bb0), 8, 0.65f, 1.f);

   std::shared_ptr<IndexBuffer> ib = std::make_shared<IndexBuffer>(renderer->m_renderDevice, indices);
   std::shared_ptr<VertexBuffer> vb = std::make_shared<VertexBuffer>(renderer->m_renderDevice, (unsigned int)verts.size(), (float*)verts.data());
   s_cabinetMesh = std::make_shared<MeshBuffer>("YargAR.Cabinet"s, vb, ib, true);
}

void RenderCabinet(Renderer* const renderer)
{
   if (!s_active || !s_cabinetOn)
      return;
   if (!s_cabinetMesh)
      BuildCabinet(renderer);
   RenderDevice* const rd = renderer->m_renderDevice;
   Shader* const shader = rd->m_basicShader;
   renderer->SetSpaceReference(PartGroupData::SpaceReference::SR_CABINET, false);
   renderer->UpdateBasicShaderMatrix();
   rd->ResetRenderState();
   rd->SetRenderState(RenderState::CULLMODE, RenderState::CULL_NONE);
   shader->SetVector(ShaderUniform::fDisableLighting_top_below, 0.f, 1.f, 0.f, 0.f);
   shader->SetVector(ShaderUniform::staticColor_Alpha, 1.f, 1.f, 1.f, 1.f);
   shader->SetAlphaTestValue(-1.f);
   const Vertex3Ds origin(0.f, 0.f, 0.f);
   for (const Board& b : s_boards)
   {
      const Material mat(b.metal ? Material::MaterialType::METAL : Material::MaterialType::BASIC, 0.2f, 0.5f, 1.f, 0.05f, 0.5f, 1.f, 1.f, b.color, RGB(20, 20, 24), 0, false, 0.f, 0.f, 0.f, 0.f, 0xFFFFFF);
      shader->SetMaterial(&mat, false);
      shader->SetTechniqueMaterial(ShaderTechnique::basic_without_texture, mat, false, false, false, false);
      rd->DrawMesh(shader, false, origin, 0.f, s_cabinetMesh, RenderDevice::TRIANGLELIST, b.start, b.count);
   }

   // Unlit, emissive parts
   const float t = (float)(Now() - s_demoStart);
   const float beat = BeatEnvelope(t);
   shader->SetTechnique(ShaderTechnique::unshaded_without_texture);
   for (const Led& led : s_leds)
   {
      vec3 c(0.02f, 0.02f, 0.02f);
      if (s_lightsOn)
         switch (s_demo)
         {
         case DEMO_IDLE: break; // The machine as it is before a coin: its own boards drive its lights, no added strips
         case DEMO_WAVE: c = Hue(led.path - t * 0.25f, 1.2f); break;
         case DEMO_CHASE:
         {
            const float d = led.path * 2.f - t;
            c = Hue(0.55f + 0.2f * sinf(t * 0.5f), 0.05f + 1.5f * powf(d - floorf(d), 6.f));
            break;
         }
         case DEMO_BEAT: c = Hue(floorf(t * kBeatsPerSecond) * 0.13f, 0.08f + 1.6f * beat); break;
         case DEMO_COILS: c = vec3(0.1f + 1.2f * beat, 0.1f + 1.1f * beat, 0.1f + 0.9f * beat); break;
         default: c = Hue(led.path * 2.f - t * 0.5f, 0.3f + 1.4f * beat); break;
         }
      shader->SetVector(ShaderUniform::staticColor_Alpha, c.x, c.y, c.z, 1.f);
      rd->DrawMesh(shader, false, led.pos, 0.f, s_cabinetMesh, RenderDevice::TRIANGLELIST, led.start, led.count);
   }
   const vec3 glass = !s_lightsOn ? vec3(0.02f, 0.02f, 0.03f) : s_demo == DEMO_IDLE ? vec3(0.10f, 0.07f, 0.16f) : Hue(t * 0.1f, 0.10f + 0.25f * beat);
   shader->SetVector(ShaderUniform::staticColor_Alpha, glass.x, glass.y, glass.z, 1.f);
   rd->DrawMesh(shader, false, s_backglassPos, 0.f, s_cabinetMesh, RenderDevice::TRIANGLELIST, s_backglassStart, s_backglassCount);
   shader->SetVector(ShaderUniform::staticColor_Alpha, 0.f, 0.f, 0.f, 1.f);
   rd->DrawMesh(shader, false, s_scorePos, 0.f, s_cabinetMesh, RenderDevice::TRIANGLELIST, s_scoreStart, s_scoreCount);
   shader->SetVector(ShaderUniform::staticColor_Alpha, 1.f, 1.f, 1.f, 1.f);

   // The table's own score display (ROM DMD...), as a flasher embedding the ScoreView window would do
   rd->SetRenderState(RenderState::ALPHABLENDENABLE, RenderState::RS_FALSE);
   rd->SetRenderState(RenderState::ZWRITEENABLE, RenderState::RS_FALSE);
   const Matrix3D onPanel(s_scoreWidth, 0.f, 0.f, 0.f, // (0,0)-(1,1), y down, to the panel facing the player
      0.f, 0.f, -s_scoreHeight, 0.f, //
      0.f, 0.f, 0.f, 0.f, //
      s_scorePos.x, s_scorePos.y, s_scorePos.z, 1.f);
   VPXRenderContext2D& context = renderer->GetAncillaryRenderContext(VPXWindowId::VPXWINDOW_ScoreView, s_scoreWidth, s_scoreHeight, false, true, 0.f, onPanel);
   for (const auto& display : g_pplayer->m_ancillaryWndRenderers[VPXWindowId::VPXWINDOW_ScoreView])
      if (display.Render(&context, display.context))
         break;
   rd->ResetRenderState();
   renderer->SetSpaceReference(PartGroupData::SpaceReference::SR_PLAYFIELD, false);
   renderer->UpdateBasicShaderMatrix();
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Camera

bool SkipFrame() { return s_active && s_wantActive && !YargARView_HasNewFrame(); }

static void Activate(Renderer* const renderer, const bool active)
{
   if (active == s_active)
      return;
   if (active)
      StartShow();
   else
      StopShow();
   s_active = active;
   s_frames = 0;
   s_slowPeriods = 0;
   s_worstFrame = 0.;
   s_statsStart = Now(); // The clock restarts with each table
   renderer->DisableStaticPrePass(active); // The camera always moves
   if (!active)
      renderer->InitLayout();
}

void BeginFrame(Renderer* const renderer)
{
   if (g_pplayer->GetCloseState() != Player::CS_PLAYING && g_pplayer->GetCloseState() != Player::CS_USER_INPUT)
      return;
   YargARView_Attach(VPinballLib::VPinballLib::Instance().GetMetalLayer());

   YargARPose pose;
   const bool hasPose = s_wantActive && YargARView_GetPose(&pose);
   Activate(renderer, hasPose);
   if (!s_active)
      return;

   UpdateShow();

   // Frame statistics. Reflections redraw the whole table when nothing is prerendered: drop them if that is too much
   const double now = Now();
   if (s_frames++ > 0)
      s_worstFrame = max(s_worstFrame, now - s_lastFrame);
   s_lastFrame = now;
   if (now - s_statsStart >= 5.)
   {
      const int fps = (int)((double)(s_frames - 1) / (now - s_statsStart) + 0.5);
      s_slowPeriods = fps < 50 ? s_slowPeriods + 1 : 0;
      const bool wasLight = s_lightReflections;
      s_lightReflections |= s_slowPeriods >= 2;
      YargARStats stats;
      YargARView_GetStats(&stats);
      PLOGI << "[ar] " << (s_play ? "Play" : kDemoNames[s_demo]) << ": " << fps << " fps, slowest frame " << (int)(s_worstFrame * 1000.) << " ms, frame preparation "
            << g_pplayer->m_logicProfiler.GetSlidingAvg(FrameProfiler::PROFILE_PREPARE_FRAME) / 1000. << " ms, wait for GPU "
            << g_pplayer->m_renderProfiler->GetSlidingAvg(FrameProfiler::PROFILE_RENDER_WAIT_SC) / 1000. << " ms, app memory " << (int)stats.memoryMB << " MB, heat level " << stats.thermalState << " of 3"
            << (s_lightReflections && !wasLight ? ", too slow: reflections reduced to the ball" : "");
      s_statsStart = now;
      s_frames = 1;
      s_worstFrame = 0.;
   }

   // Table space (x right, y to the player, z up, VPU) to the room (ARKit: y up, meters), then to the camera. Views must
   // be orthonormal for shading, so everything is kept in VPU and the scale goes to the projection (as VRDevice does).
   const PinTable* const table = g_pplayer->m_ptable;
   const float scale = kVpuToMeters * pose.scale;
   const float slope = ANGTORAD(table->GetPlayfieldSlope());
   const float cx = 0.5f * (table->m_left + table->m_right), halfLength = 0.5f * (table->m_bottom - table->m_top);
   const float pfHeight = table->m_groundToLockbarHeight - table->m_glassBottomHeight;
   const Matrix3D toBottom = Matrix3D::MatrixTranslate(-cx, -table->m_bottom, 0.f);
   const Matrix3D pfRot(1.f, 0.f, 0.f, 0.f, //
      0.f, -sinf(slope), cosf(slope), 0.f, //
      0.f, cosf(slope), sinf(slope), 0.f, //
      0.f, 0.f, 0.f, 1.f);
   const Matrix3D cabRot(1.f, 0.f, 0.f, 0.f, //
      0.f, 0.f, 1.f, 0.f, //
      0.f, 1.f, 0.f, 0.f, //
      0.f, 0.f, 0.f, 1.f);
   const float c = cosf(pose.yaw), s = sinf(pose.yaw);
   const Matrix3D anchor(c, 0.f, -s, 0.f, //
      0.f, 1.f, 0.f, 0.f, //
      s, 0.f, c, 0.f, //
      pose.position[0] / scale, pose.position[1] / scale, pose.position[2] / scale, 1.f);
   Matrix3D camera = Matrix3D::MatrixIdentity();
   for (int row = 0; row < 4; row++)
      for (int col = 0; col < 4; col++)
         camera.m[row][col] = pose.view[row * 4 + col]; // Column major with column vectors is row major with row vectors
   camera._41 /= scale;
   camera._42 /= scale;
   camera._43 /= scale;
   const Matrix3D roomToCamera = anchor * camera;
   const Matrix3D view = toBottom * pfRot * Matrix3D::MatrixTranslate(0.f, pfHeight, halfLength) * roomToCamera;
   s_cabView = toBottom * cabRot * Matrix3D::MatrixTranslate(0.f, 0.f, halfLength) * roomToCamera;

   constexpr float zNear = 0.05f, zFar = 15.f;
   const float halfW = zNear / pose.focalX, halfH = zNear / pose.focalY;
   Matrix3D proj = Matrix3D::MatrixIdentity();
   proj.SetPerspectiveOffCenterRH(halfW * (pose.offsetX - 1.f), halfW * (pose.offsetX + 1.f), halfH * (pose.offsetY - 1.f), halfH * (pose.offsetY + 1.f), zNear, zFar);
   renderer->SetViewProj(view, Matrix3D::MatrixScale(scale) * proj);
}

void Shutdown()
{
   // The table's parts are being released: forget them without touching them
   s_active = false;
   s_wantActive = false;
   s_play = false;
   s_lightReflections = false;
   s_scriptReady = false; // The helper Sub lives in the table's script
   s_lightsLocked = false;
   s_activeSol = 0;
   s_demo = DEMO_IDLE;
   s_lights.clear();
   s_droppedTargets.clear();
   s_cabinetMesh = nullptr;
   YargARView_Detach();
}

}

// Called by the AR view's buttons (main thread, which is also the game's thread)
extern "C" void YargAR_OnActive(int active) { YargAR::s_wantActive = active != 0; }
extern "C" void YargAR_OnPlay(int play)
{
   if (YargAR::s_active && g_pplayer)
      YargAR::SetDemo(YargAR::DEMO_IDLE); // Gives lights and coils back to the table
   YargAR::s_play = play != 0;
}
extern "C" void YargAR_OnStepDemo(int step)
{
   if (YargAR::s_active && !YargAR::s_play && g_pplayer)
      YargAR::SetDemo(YargAR::s_demo + step);
}
extern "C" int YargAR_OnToggle(int what) // Returns the new state
{
   bool& flag = what == 0 ? YargAR::s_lightsOn : what == 1 ? YargAR::s_soundOn : what == 2 ? YargAR::s_coilsOn : YargAR::s_cabinetOn;
   flag = !flag;
   if (what == 2 && !flag && YargAR::s_active && g_pplayer)
      YargAR::RestCoils();
   return flag ? 1 : 0;
}
extern "C" const char* YargAR_DemoName() { return YargAR::kDemoNames[YargAR::s_demo]; }

#else

namespace YargAR
{
bool IsActive() { return false; }
bool HidesGame() { return false; }
bool HasLightReflections() { return false; }
bool SkipFrame() { return false; }
void BeginFrame(Renderer*) { }
const Matrix3D& GetCabinetView() { static const Matrix3D identity = Matrix3D::MatrixIdentity(); return identity; }
void RenderCabinet(Renderer*) { }
void Shutdown() { }
}

#endif
