/* Desktop-only binocular composition core (shared by Windows and Linux).
   Input eye textures are read-only. Align projection tangents at infinity;
   preserve left-eye near-field dominance. */
static const char s26hq_vs[]="#version 330 core\nout vec2 uv;void main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);uv=p;gl_Position=vec4(p*2.-1.,0,1);}";
static const char s26hq_fs[]="#version 330 core\nin vec2 uv;out vec4 color;uniform sampler2D eyeL,eyeR;uniform int singleEye;uniform vec4 boundsL,boundsR,viewBox;\n"
"void main(){vec2 t=mix(viewBox.xy,viewBox.zw,uv);vec2 l=(t-boundsL.xy)/(boundsL.zw-boundsL.xy);vec2 r=(t-boundsR.xy)/(boundsR.zw-boundsR.xy);"
"if(singleEye!=0){color=vec4(texture(eyeL,clamp(l,vec2(0),vec2(1))).rgb,1);return;}"
"float lo=max(boundsL.x,boundsR.x),hi=min(boundsL.z,boundsR.z);float a=smoothstep(mix(lo,hi,.80),mix(lo,hi,.94),t.x);"
"if(l.x<0.||l.x>1.)a=1.;if(r.x<0.||r.x>1.)a=0.;"
"color=vec4(mix(texture(eyeL,clamp(l,vec2(0),vec2(1))).rgb,texture(eyeR,clamp(r,vec2(0),vec2(1))).rgb,a),1.);}";
static i32 s26hq_box(const float l[4],const float r[4],i32 w,i32 h,float box[4]){
    if(w<1||h<1)return 0;
    for(i32 k=0;k<4;k++)if(!(l[k]>-100&&l[k]<100&&r[k]>-100&&r[k]<100))return 0;
    if(l[2]<=l[0]||r[2]<=r[0]||l[3]<=l[1]||r[3]<=r[1])return 0;
    float left=l[0]<r[0]?l[0]:r[0],right=l[2]>r[2]?l[2]:r[2];
    float bottom=l[1]>r[1]?l[1]:r[1],top=l[3]<r[3]?l[3]:r[3];
    float overlap=(l[2]<r[2]?l[2]:r[2])-(l[0]>r[0]?l[0]:r[0]);
    if(top-bottom<.01f||overlap<.01f)return 0;
    float width=right-left,height=top-bottom,aspect=(float)w/h;
    if(width/height>aspect)width=height*aspect;else height=width/aspect;
    float cx=(left+right)*.5f,cy=(bottom+top)*.5f;
    box[0]=cx-width*.5f;box[1]=cy-height*.5f;box[2]=cx+width*.5f;box[3]=cy+height*.5f;return 1;
}
