#include "input.h"

namespace input {

bool Controllers::init(const std::string& manifestPath, std::string* err) {
  auto I = vr::VRInput();
  if (!I) {
    if (err) *err = "no IVRInput";
    return false;
  }
  vr::EVRInputError e = I->SetActionManifestPath(manifestPath.c_str());
  if (e != vr::VRInputError_None) {
    if (err) *err = "SetActionManifestPath(" + manifestPath + ") failed: " + std::to_string(int(e));
    return false;
  }
  I->GetActionSetHandle("/actions/framegrab", &set_);
  I->GetActionHandle("/actions/framegrab/in/grab", &grab_);
  I->GetActionHandle("/actions/framegrab/in/stick", &stick_);
  I->GetActionHandle("/actions/framegrab/in/aim", &aim_);
  I->GetActionHandle("/actions/framegrab/in/tip", &tip_);
  I->GetActionHandle("/actions/framegrab/in/raw", &raw_);
  I->GetActionHandle("/actions/framegrab/out/haptic", &haptic_);
  I->GetInputSourceHandle("/user/hand/left", &src_[0]);
  I->GetInputSourceHandle("/user/hand/right", &src_[1]);
  return ok_ = true;
}

void Controllers::poll(bool exclusive) {
  if (!ok_) return;
  auto I = vr::VRInput();
  vr::VRActiveActionSet_t as{};
  as.ulActionSet = set_;
  as.nPriority = exclusive ? vr::k_nActionSetOverlayGlobalPriorityMin : 0;
  I->UpdateActionState(&as, sizeof as, 1);
  for (int i = 0; i < 2; ++i) {
    Hand& h = hand[i];
    h.valid = false;
    // The OpenXR aim pose points where a laser should; older controllers have "tip"; raw is the last resort.
    struct {
      vr::VRActionHandle_t a;
      const char* name;
    } poses[] = {{aim_, "aim"}, {tip_, "tip"}, {raw_, "raw"}};
    for (auto& p : poses) {
      vr::InputPoseActionData_t d{};
      if (I->GetPoseActionDataForNextFrame(p.a, vr::TrackingUniverseStanding, &d, sizeof d, src_[i]) ==
              vr::VRInputError_None &&
          d.bActive && d.pose.bPoseIsValid) {
        h.valid = true;
        h.aim = d.pose.mDeviceToAbsoluteTracking;
        h.poseName = p.name;
        break;
      }
    }
    vr::InputDigitalActionData_t g{};
    I->GetDigitalActionData(grab_, &g, sizeof g, src_[i]);
    bool was = h.grab;
    h.grab = g.bActive && g.bState;
    h.grabEdge = h.grab && !was;
    vr::InputAnalogActionData_t s{};
    I->GetAnalogActionData(stick_, &s, sizeof s, src_[i]);
    h.stickX = s.bActive ? s.x : 0;
    h.stickY = s.bActive ? s.y : 0;
  }
}

void Controllers::buzz(int i, float amplitude, float seconds) {
  if (ok_ && i >= 0 && i < 2) vr::VRInput()->TriggerHapticVibrationAction(haptic_, 0, seconds, 160, amplitude, src_[i]);
}

}  // namespace input
