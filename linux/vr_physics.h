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

// Called once per rendered VR frame with the right hand's world-space palm grip position
// and row-major 3x3 orientation matrix. Drives any latched held Newton body in 6DOF.
void Tick(bool handValid, const float handPos[3], const float handRotRM[9], bool grabHeld);

// Returns true if a physics body is currently latched and carried by the VR hand.
bool IsHolding();

// If holding a body, writes estimated finger curl (0..1) around the held body's size.
bool GetHeldFingerCurl(float outCurl[5]);

} // namespace vrphys
