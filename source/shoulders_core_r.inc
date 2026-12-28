/* S26R/FV: independent continuous shoulder/torso heading core (shared by Windows and Linux).
   Operates in raw application tracking space. No camera, character, physics, recenter,
   or inventory writes. */
typedef struct {
    float yaw, inputYaw, turnRate, headReference;
    i64 time;
    u32 epoch;
    u8 valid, following, reach, trackerSeen, headSeen, headVertical;
} S26RShoulders;

static float s26r_angle(float x) {
    return h5755eb_wrap_pi(x);
}
/* FV: guard the projected heading near the vertical singularity. Pitch and
   roll never tilt shoulder volumes. This reference is local to shoulders/Body
   movement; it does not change the submitted camera pose or recenter basis. */
static float s26fv_head_reference(S26RShoulders* st,float yaw,float horizontal){
    if(!(horizontal>=0.0f&&horizontal<=1.1f))horizontal=0.0f;
    if(horizontal<0.25f)st->headVertical=1;
    else if(horizontal>0.35f)st->headVertical=0;
    if(!st->headVertical){st->headReference=yaw;st->headSeen=1;}
    return st->headSeen?st->headReference:0.0f;
}
/* Continuous time-based heading. OpenXR poses are already predicted; only
   follow gain uses measured turn speed, never an extrapolated future position.
   A reach marks intent but cannot freeze heading or locomotion. */
static void s26fv_follow(S26RShoulders* st,i64 now,u32 epoch,i32 valid,
                         float target,i32 reach,i32 tracked){
    if(!valid||now<=0||!(target>=-3.142f&&target<=3.142f)){
        st->valid=0;st->reach=0;st->following=0;st->turnRate=0;
        st->headSeen=0;st->headVertical=0;st->trackerSeen=0;return;
    }
    if(!st->valid||st->epoch!=epoch||now<st->time||now-st->time>250000000LL){
        st->yaw=target;st->inputYaw=target;st->turnRate=0;st->valid=1;
        st->epoch=epoch;st->time=now;st->following=0;st->reach=reach?1:0;
        st->trackerSeen=tracked?1:0;return;
    }
    if(now==st->time)return;
    float dt=(float)(now-st->time)*0.000000001f;st->time=now;
    if(dt>0.05f)dt=0.05f;
    if(st->trackerSeen!=(tracked?1:0)){st->inputYaw=target;st->turnRate=0;}
    st->trackerSeen=tracked?1:0;st->reach=reach?1:0;
    float speed=h9_abs(s26r_angle(target-st->inputYaw))/dt;st->inputYaw=target;
    if(speed>6.283185307f)speed=6.283185307f;
    float rateAlpha=(12.0f*dt)/(1.0f+6.0f*dt);
    st->turnRate+=(speed-st->turnRate)*rateAlpha;
    float gain=tracked?14.0f:6.0f+st->turnRate*2.0f;
    if(gain>14.0f)gain=14.0f;
    float alpha=(gain*dt)/(1.0f+0.5f*gain*dt);
    float delta=s26r_angle(target-st->yaw),step=delta*alpha;
    float limit=6.283185307f*dt; /* bounded 360 degrees/sec, never a hard snap */
    if(step>limit)step=limit;
    if(step<-limit)step=-limit;
    st->yaw=s26r_angle(st->yaw+step);
    st->following=h9_abs(delta)>0.001745329f;
}
static void s26r_shoulder_step(S26RShoulders* st,i64 now,u32 epoch,i32 valid,
                               float headYaw,i32 reach,float handYaw,i32 hands){
    float target=headYaw;
    /* Hands corroborate, never override, heading. Raised/crossed/behind-head
       hands are excluded by the caller, so a reach cannot steer the shoulders. */
    float hd=s26r_angle(handYaw-headYaw);
    if(hands&&h9_abs(hd)<0.785398164f)target=s26r_angle(target+0.20f*hd);
    s26fv_follow(st,now,epoch,valid,target,reach,0);
}
static void s26fg_shoulder_step(S26RShoulders* st,i64 now,u32 epoch,i32 valid,
                                float head,i32 reach,float hand,i32 hands,
                                i32 tracked,float waist){
    if(tracked)s26fv_follow(st,now,epoch,valid,waist,reach,1);
    else s26r_shoulder_step(st,now,epoch,valid,head,reach,hand,hands);
}
