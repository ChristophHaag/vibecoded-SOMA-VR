#pragma once

namespace vrphys {

using LogFn = void (*)(const char*, ...);

// Hook exported Newton physics C symbols (NewtonBodyAddForce, NewtonBodyAddTorque,
// NewtonBodySetVelocity) and resolve NewtonBodyGetMatrix / GetMassMatrix / GetAABB / SetOmega.
bool InstallHooks(LogFn logFn);

// Enable or disable 6DOF physical hand grabbing (active during VR gameplay).
void SetEnabled(bool enabled);

// Restrict 6DOF palm grabbing strictly to SOMA's free-grab state (ePlayerState_Grab == 1),
// so constrained joints (drawers, doors, levers, wheels) are never hijacked.
void SetGrabStateActive(bool active);

// Called once per rendered VR frame with both hands' world-space palm grip poses.
// Supports single-hand 6DOF carrying/rotating/throwing and two-handed carry/stabilization.
// Returns bitmask of hands that newly latched this frame (bit 0 = left, bit 1 = right) for haptics.
int Tick(const bool handValid[2],
         const float handPos[2][3],
         const float handRotRM[2][9],
         const bool grabHeld[2]);

// Pass the focused entity's name from d_GetClosestEntity so newly latched items can
// match Windows authored grips from source/authored_grips_el.inc.
void NoteFocusedEntityName(const char* name);

// Register script-owned authored grip profile for a specific body/owner (VRCOMFORT/GRIPMODEL).
void RegisterGripProfile(const void* rawNewton, void* owner, const char* profile);
void ClearGripProfiles();

// Returns true if a physics body is currently latched and carried by the VR hand(s).
bool IsHolding();
const void* GetHeldBody(int hand = -1);
bool IsBodyHeld(const void* rawNewton);

// Force-latch a specific loose Newton body into `hand` (0=L, 1=R) for phone/holster retrieval.
bool ForceLatchBody(int hand, const void* rawNewton, const float handPos[3],
                    const float handRotRM[9], const char* itemName);
// Immediately latch SOMA's active ePlayerState_Grab body (from SetupGrab / d_GetClosestEntity)
// so Windows PlayerState_Interact_Grab.hps (which skips AddForce/AddTorque in VR) tracks 6DOF.
bool LatchGrabStateBody(void* bodyWrapper, const void* rawNewton,
                        const char* itemName, int preferredHand);
void ReleaseBody(const void* rawNewton);
void ReleaseHand(int hand);

// If hand (0=left, 1=right) is holding the body, writes finger curl (0..1) around it
// (using authored grip curls from source/authored_grips_el.inc when available).
bool GetHeldFingerCurl(int hand, float outCurl[5]);

} // namespace vrphys
