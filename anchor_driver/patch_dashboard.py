#!/usr/bin/env python3
"""Make SteamVR's float-in-world windows hang from Frame Home's world anchor (the framehome driver's device).

SteamOS keeps /opt read-only, so nothing there is changed: a patched copy of the dashboard's script is bind-mounted
over the original, made again from the current original at every boot (a SteamVR update is picked up then).
    sudo python3 patch_dashboard.py            patch now and at every boot
    sudo python3 patch_dashboard.py apply      patch now (what the boot service runs)
    sudo python3 patch_dashboard.py restore    SteamVR's own dashboard again, now and after boots
Restart SteamVR afterwards.
"""
import glob, os, subprocess, sys

DASH = '/opt/steamvr/resources/webinterface/dashboard'
ANCHOR = '/devices/framehome/framehome_anchor'
GLIDE = '/devices/framehome/framehome_glide'   # the driver's glide device: windows slide on it, at the compositor's rate
MARK = '/*framehome-anchor*/'
HOME = os.environ.get('FRAMEHOME_DIR') or '/home/steamos/frame-home'
OUT = os.path.join(HOME, 'steamvr-dashboard')
UNIT = '/etc/systemd/system/framehome-dashboard.service'
IDENT = '{xfDeviceToAbsoluteTracking:(0,a.vxi)(),vVelocity:{x:0,y:0,z:0},eTrackingResult:a.MVt.TrackingResult_Running_OK,bPoseIsValid:!0}'

EDITS = [
    # Which device a dock location hangs from: World is the anchor while it is there, else the standing origin.
    # __fhFace: a window turned to look straight at you; __fhHeadY: your eye height in the anchor's space;
    # __fhRecenter: after a recenter, a world window goes up or down by how much your eye height changed since it was
    # put there (sat down, stood up).
    ('function St(e){switch(e){case a.yWq.LeftHand:return c.v_;case a.yWq.RightHand:return c.Ww;default:return""}}',
     MARK + 'function __fhA(){try{const[p]=VRHTML.GetPose("%(A)s",a.muq.Standing);return p&&p.bPoseIsValid?p:null}catch(e){return null}}'
     'function __fhFace(s){try{const[h]=VRHTML.GetPose("/user/head",a.muq.Standing);if(!h||!s||!s.translation)return s;'
     'const p=h.xfDeviceToAbsoluteTracking.translation,x=p.x-s.translation.x,z=p.z-s.translation.z;if(x*x+z*z<1e-4)return s;'
     'const y=p.y-s.translation.y,ya=Math.atan2(x,z)/2,pb=-Math.atan2(y,Math.sqrt(x*x+z*z))/2,ca=Math.cos(ya),sa=Math.sin(ya),cb=Math.cos(pb),sb=Math.sin(pb);'
     'return Object.assign({},s,{rotation:{w:ca*cb,x:ca*sb,y:sa*cb,z:-sa*sb}})}catch(e){console.warn("[framehome] face",e);return s}}'
     'function __fhHeadY(){try{const A=__fhA(),[h]=VRHTML.GetPose("/user/head",a.muq.Standing);if(!A||!h)return null;'
     'return VRHTML.ChangeBasis(h.xfDeviceToAbsoluteTracking,A.xfDeviceToAbsoluteTracking).translation.y}catch(e){return null}}'
     'function __fhRecenter(w){try{const f=w.props&&w.props.frame,x=w.state&&w.state.xfTransform;'
     'if(!f||!x||!x.translation||f.docking.dockLocation!=a.yWq.World||f.docking.beingDragged||w.state.sParentDevice!="%(A)s"||null==w.m_fhY)return;'
     'const y=__fhHeadY();if(null==y)return;const d=y-w.m_fhY;w.m_fhY=y;if(Math.abs(d)<.02)return;'
     'const n=Object.assign({},x,{translation:Object.assign({},x.translation,{y:x.translation.y+d})});'
     'w.setState({xfTransform:n}),f.docking.m_mapLastRelativeTransformForDockLocation.set(a.yWq.World,n)}catch(e){console.warn("[framehome] recenter",e)}}'
     'function St(e){switch(e){case a.yWq.LeftHand:return c.v_;case a.yWq.RightHand:return c.Ww;'
     'case a.yWq.World:case a.yWq.Theater:return __fhA()?"%(A)s":"";default:return""}}'
     # theater too: its screen placed in the world (the anchor's space), so it stays put while you walk with the stick
     'function __fhTh(e){const A=__fhA();return e&&A?VRHTML.ChangeBasis(e,A.xfDeviceToAbsoluteTracking):e}'
     'setTimeout((()=>{const p=__fhA();console.log("[framehome] world anchor "+(p?JSON.stringify(p.xfDeviceToAbsoluteTracking.translation):"missing"))}),8e3);' % {'A': ANCHOR}),
    # Picking a window up: its current parent is the anchor, not the origin; it turns to face you as you take it.
    ('default:i=' + IDENT + '}if(!i||!n)return;t.docking.SetBeingDragged(!0);let s=VRHTML.MultiplyTransforms(i.xfDeviceToAbsoluteTracking,this.state.xfTransform),',
     'default:i=this.state.sParentDevice=="%s"&&__fhA()||' % ANCHOR + IDENT + '}if(!i||!n)return;t.docking.SetBeingDragged(!0);__fhDrag(!0);__fhUnsize(this);'
     'let s=VRHTML.MultiplyTransforms(i.xfDeviceToAbsoluteTracking,this.state.xfTransform);'
     'console.log("[framehome] grab dock="+t.docking.dockLocation+" parent="+this.state.sParentDevice+" win "+JSON.stringify(s)+" head "+JSON.stringify((VRHTML.GetPose("/user/head",a.muq.Standing)[0]||{}).xfDeviceToAbsoluteTracking)+" hand "+JSON.stringify(n.xfDeviceToAbsoluteTracking));'
     't.docking.dockLocation!=a.yWq.LeftHand&&t.docking.dockLocation!=a.yWq.RightHand&&(s=__fhFace(s),console.log("[framehome] faced "+JSON.stringify(s&&s.rotation)));let '),
    # Dropping it in the world: relative to the anchor (St(t) names the same device); your eye height then noted.
    ('default:i=o}const[l]=VRHTML.GetPose(this.m_sMoveDevicePath',
     'default:i=t==a.yWq.World&&__fhA()||o}console.log("[framehome] drop at "+t+" anchor="+!!__fhA());const[l]=VRHTML.GetPose(this.m_sMoveDevicePath'),
    ('d=VRHTML.ChangeBasis(u,i.xfDeviceToAbsoluteTracking);this.m_flPushDistance=0,',
     'd=VRHTML.ChangeBasis(u,i.xfDeviceToAbsoluteTracking);this.m_flPushDistance=0,this.m_fhY=t==a.yWq.World&&__fhA()?__fhHeadY():null,'),
    # Floated straight from the dashboard: the dashboard's place, relative to the anchor.
    ('t.translation={x:e.translation.x,y:e.translation.y,z:e.translation.z},this.setState({xfTransform:t})',
     't.translation={x:e.translation.x,y:e.translation.y,z:e.translation.z};{const q=this.state.sParentDevice=="%s"&&__fhA();'
     'q&&(t=VRHTML.ChangeBasis(t,q.xfDeviceToAbsoluteTracking)),this.m_fhY=q?__fhHeadY():null}this.setState({xfTransform:t})' % ANCHOR),
    # The right stick while carrying one: right up to you, and out as far as you like.
    ('base_distance:i,min_distance:.25,max_distance:5,scroll_speed:10',
     'base_distance:i,min_distance:.05,max_distance:1e5,scroll_speed:10'),
    # Holding recenter: world windows follow your eye height too (SteamVR only did this for theater mode).
    ('e&&this.setState({xfTransform:e})}}),100)}),{name:"Recalc Theater position on standing reset"}',
     'e&&this.setState({xfTransform:e})}}),100),window.setTimeout((()=>__fhRecenter(this)),350)}),{name:"Recalc Theater position on standing reset"}'),
]

# App spots and layouts (module scope, beside the anchor's helpers). Frame Home and its panel talk to this through
# SteamVR's settings, section "framehome":
#   spots   (Frame Home writes) the home's app spots: "snap w h px py pz qw qx qy qz;" each, in the anchor's space
#   drag    (this writes) true while a window is carried: Frame Home shows the spots then
#   target  (this writes) while one is carried, the spot it would go onto: its place in spots ("-1": none)
#   windows (this writes) the windows in the world: [{k: overlay key, n: name, c: centre, q: turn, h: height}]
#   apply   (the panel writes) "nonce|[...]" a layout: each window found (or waited for, 90 s), floated, sized, placed
# A window let go of on a spot: on a snap zone it takes the zone's place, turn and size (its height set through the
# frame's main panel height override, patched into systemui.js); on a plain spot it lies flat there at its own size.
FH_HELPERS = (
    'const __fhWins=new Set;let __fhTgt=null,__fhTgtT=0,__fhTgtSent=null,__fhTracking=!1,__fhSpots=[],__fhSpotsRaw=null,__fhNonce=null,__fhPending=[],__fhPubbed=null,__fhPubT=0,__fhDragOn=!1,__fhBusy=0,__fhWorking=!1,__fhGen=0;'
    'function __fhSet(k,v){try{VRHTML.VRSettings.Set("framehome",k,v)}catch(e){console.warn("[framehome] set "+k,e)}}'
    'function __fhGet(k){try{return VRHTML.VRSettings.Get("framehome",k)}catch(e){return null}}'
    # Taken off a spot: back to its own size as it's carried, eased over a quarter second. A window's origin is its bottom
    # edge's middle, its bar: that stays in your hand while the window above it shrinks or grows.
    'let __fhGliding=0;function __fhGlideOk(){try{const[p]=VRHTML.GetPose("%(G)s",a.muq.Standing);return!!(p&&p.bPoseIsValid)}catch(e){return!1}}'
    'function __fhMulQ(a,b){return{w:a.w*b.w-a.x*b.x-a.y*b.y-a.z*b.z,x:a.w*b.x+a.x*b.w+a.y*b.z-a.z*b.y,y:a.w*b.y-a.x*b.z+a.y*b.w+a.z*b.x,z:a.w*b.z+a.x*b.y-a.y*b.x+a.z*b.w}}'
    'function __fhUnsize(w){const s0=__fhGetScale(w);__fhHasHeight(w)&&__fhHeight(w,null);if(Math.abs(s0-1)<.002)return;'
    'const gen=w.m_fhGlide=(w.m_fhGlide||0)+1,t0=performance.now(),T=240,step=()=>{if(gen!==w.m_fhGlide)return;'
    'const k=Math.min(1,(performance.now()-t0)/T),e=1-Math.pow(1-k,3);__fhSetScale(w,s0+(1-s0)*e);k<1&&setTimeout(step,8)};step()}'
    'function __fhDrag(on){on=!!on;if(__fhDragOn!=on){__fhDragOn=on;on||__fhTarget(-1);__fhSet("drag",on);'
    # picked up: out of the windows walls hide straight away (the others as last measured); let go of: measured again
    'on?__fhPubHeld():setTimeout((()=>__fhPublish(!0)),700)}}'
    'function __fhPubHeld(){try{const j=JSON.stringify([...__fhWins].filter(__fhOut).map((w=>__fhSeen.get(__fhKey(w.props.frame)))).filter(Boolean));'
    'j!==__fhPubbed&&(__fhPubbed=j,__fhSet("windows",j))}catch(e){console.warn("[framehome] held",e)}}'
    # the spot the carried window would go onto (its index in "spots", -1 none), told to Frame Home to light it up; with
    # fit, where the window will be on it (its width, height and middle across and up the spot), so its outline hugs it
    'function __fhTarget(i,fit){const v=i>=0&&fit?i+" "+fit.map((x=>x.toFixed(3))).join(" "):String(i);v!==__fhTgtSent&&(__fhTgtSent=v,__fhSet("target",v))}'
    'function __fhRot(q,v){const tx=2*(q.y*v.z-q.z*v.y),ty=2*(q.z*v.x-q.x*v.z),tz=2*(q.x*v.y-q.y*v.x);'
    'return{x:v.x+q.w*tx+(q.y*tz-q.z*ty),y:v.y+q.w*ty+(q.z*tx-q.x*tz),z:v.z+q.w*tz+(q.x*ty-q.y*tx)}}'
    'function __fhInv(q){return{w:q.w,x:-q.x,y:-q.y,z:-q.z}}'
    'function __fhSub(u,v){return{x:u.x-v.x,y:u.y-v.y,z:u.z-v.z}}'
    'function __fhAdd(u,v){return{x:u.x+v.x,y:u.y+v.y,z:u.z+v.z}}'
    'function __fhWait(ms){return new Promise((r=>setTimeout(r,ms)))}'
    # a turn from four numbers, made unit length; null when they aren't one (zeros, NaN, Infinity)
    'function __fhQ(w,x,y,z){const n=Math.hypot(w,x,y,z);return isFinite(n)&&n>1e-6?{w:w/n,x:x/n,y:y/n,z:z/n}:null}'
    'function __fhNums(v,n){return Array.isArray(v)&&v.length==n&&v.every((x=>"number"==typeof x&&isFinite(x)))}'
    'function __fhKey(f){const p=f.activePage;return p&&p.summonOverlayKey||f.associatedSummonOverlayKeys&&f.associatedSummonOverlayKeys[0]||""}'
    'function __fhName(f){const p=f.activePage;return String(p&&p.title||f.title||__fhKey(f))}'
    'function __fhWorld(w){const f=w.props.frame;return!!(f&&w.state.xfTransform&&w.state.xfTransform.rotation&&f.docking.dockLocation==a.yWq.World&&!f.docking.beingDragged&&w.state.sParentDevice=="%(A)s")}'
    # the window's middle and size, in the anchor's space: from its panel's left, right, top and bottom anchors
    'function __fhMeasure(w){const f=w.props.frame,p=f&&f.activePage,A=__fhA();if(!p||!A||!p.GetPanelAnchorID)return Promise.resolve(null);'
    'const ids=[a.OiK.CenterLeft,a.OiK.CenterRight,a.OiK.TopCenter,a.OiK.BottomCenter].map((o=>p.GetPanelAnchorID(o)));'
    # (an answer that never comes, the dashboard's link to SteamVR dropped: given up on after 2 s, never waited on forever)
    'return Promise.race([Promise.all(ids.map((id=>a.uS7.getInstance().requestSGTransform(__fhSG(id),0)))).then((xs=>{'
    'const P=xs.map((x=>VRHTML.ChangeBasis(x,A.xfDeviceToAbsoluteTracking).translation)),dd=(u,v)=>Math.hypot(u.x-v.x,u.y-v.y,u.z-v.z);'
    'if(P.some((t=>!t||!isFinite(t.x+t.y+t.z))))return null;'
    'const r=__fhSub(P[1],P[0]),u=__fhSub(P[2],P[3]),n={x:r.y*u.z-r.z*u.y,y:r.z*u.x-r.x*u.z,z:r.x*u.y-r.y*u.x},nl=Math.hypot(n.x,n.y,n.z)||1;return{c:{x:(P[0].x+P[1].x)/2,y:(P[0].y+P[1].y)/2,z:(P[0].z+P[1].z)/2},w:dd(P[0],P[1]),h:dd(P[2],P[3]),s:xs[0]&&xs[0].scale?xs[0].scale.y:0,n:{x:n.x/nl,y:n.y/nl,z:n.z/nl},r:r,u:u}})),__fhWait(2e3).then((()=>null))]).catch((e=>null))}'
        # (a panel's anchor ids are already whole: "system.standalone::<key>_CenterLeft"; a bare one is the dashboard's)
    'function __fhSG(id){return String(id).includes("::")?id:(0,a.nXw)(c.C6,id)}'
    'function __fhHeight(w,h){const f=w.props.frame;f&&f.size&&f.size.m_fhH&&(0,s.runInAction)((()=>f.size.m_fhH.set(h)))}'
    'function __fhGetScale(w){const f=w.props.frame,b=f&&f.size&&f.size.m_fhScale,v=b&&b.get();return null!=v&&v>.01?v:1}'
    'function __fhSetScale(w,v){const f=w.props.frame,b=f&&f.size&&f.size.m_fhScale;b&&(0,s.runInAction)((()=>b.set(Math.abs(v-1)<1e-4?null:v)))}'
    'function __fhHasHeight(w){const f=w.props.frame;return!!(f&&f.size&&f.size.m_fhH&&null!=f.size.m_fhH.get())}'
    # the first measure showing the change waited for (want): SteamVR applies a size in one step, so that one is final.
    # Each is a round trip (about 0.1 s). null after ms.
    'async function __fhAwait(w,want,ms){const t0=Date.now();while(Date.now()-t0<(ms||800)){const m=await __fhMeasure(w);if(m&&(!want||want(m)))return m;await __fhWait(10)}return null}'
    # its middle (measured: m) moved to ctr, turned to q, in one step (a window sized keeps its middle where it is)
    'function __fhPut(w,m,ctr,q){const f=w.props.frame,x=w.state.xfTransform,off=__fhRot(__fhInv(x.rotation),__fhSub(m.c,x.translation)),'
    'n=Object.assign({},x,{translation:__fhSub(ctr,__fhRot(q,off)),rotation:q});w.setState({xfTransform:n}),f.docking.m_mapLastRelativeTransformForDockLocation.set(a.yWq.World,n)}'
    # the height setting for a height h: the window's height over its scale; once it's been sized, as that came out
    'function __fhGuess(w,h,m,cur){const S=w.m_fhS;if(S)return S[0]*h/S[1];if(m.s>.01)return h/m.s;return null!=cur?cur*h/m.h:h}'
    'function __fhNote(w,o,h){h>.01&&(w.m_fhS=[o,h])}'
    'function __fhSlerp(a,b,t){let d=a.w*b.w+a.x*b.x+a.y*b.y+a.z*b.z;const s=d<0?-1:1;d*=s;if(d>.9995)return __fhQ(a.w+(s*b.w-a.w)*t,a.x+(s*b.x-a.x)*t,a.y+(s*b.y-a.y)*t,a.z+(s*b.z-a.z)*t)||b;'
    'const th=Math.acos(d),k0=Math.sin((1-t)*th)/Math.sin(th),k1=s*Math.sin(t*th)/Math.sin(th);return{w:a.w*k0+b.w*k1,x:a.x*k0+b.x*k1,y:a.y*k0+b.y*k1,z:a.z*k0+b.z*k1}}'
    # placed: sized at once (h: a height; null: its own size again; undefined: as it is), its middle held still as it
    # is, then glides there (easing in, about a quarter of a second), turning on the way. Worked out from the window's
    # own place, never mixed with a measure that may be from before it (a window's origin is its bottom edge's
    # middle: its middle is half its height up from it), the measure (m) only for its size. The height setting is the
    # height over the window's scale, so it's right first time; measured once after, and sized again only if not.
    'async function __fhPlace(w,ctr,q,h,m){const f=w.props.frame;if(!f||!__fhWorld(w))return!1;m=m||await __fhMeasure(w);if(!m||m.h<.01||!__fhWorld(w))return!1;'
    # Sized by its transform's scale, not its panel's height: a scale is only a number in the transform SteamVR already
    # has (moved and sized in the same step, nothing laid out again), where a new height makes the app's panel lay
    # itself out again each step (what made sliding and sizing lag). Own size: scale 1. (A window sized the old way,
    # by height, keeps that height until it's taken off its spot.)
    'const x0=w.state.xfTransform,q0=x0.rotation,s0=__fhGetScale(w),own=null===h,s1=own?1:h>0?s0*h/m.h:s0,'
    'h1=m.h*s1/s0,sizing=Math.abs(s1-s0)>.002*s0,gen=w.m_fhGlide=(w.m_fhGlide||0)+1;'
    'const mid=(t,r,hh)=>__fhAdd(t,__fhRot(r,{x:0,y:hh/2,z:0})),org=(c,r,hh)=>__fhSub(c,__fhRot(r,{x:0,y:hh/2,z:0})),c0=mid(x0.translation,q0,m.h),'
    'set=(c,r,sc,last)=>{const x=w.state.xfTransform,t=Object.assign({},x,{translation:org(c,r,m.h*sc/s0),rotation:r});__fhSetScale(w,sc);'
    'w.setState({xfTransform:t});last&&f.docking.m_mapLastRelativeTransformForDockLocation.set(a.yWq.World,t)};'
    # It grows (or shrinks) as it slides, its middle each step where its size so far puts it; it lands at its new
    # size, its middle on the spot's.
    'const far=Math.hypot(ctr.x-c0.x,ctr.y-c0.y,ctr.z-c0.z),T=far<.005&&!sizing?0:Math.min(320,180+200*far);let steps=0,worst=0,t0=performance.now(),prev=t0;'
    # Smoothly: on the driver's glide device. The window is handed to it where it is (the device held at the offset
    # from its place to where it is now), and the driver eases that offset away at the compositor's own rate; the
    # dashboard only grows it meanwhile. Then it's handed back to the anchor, at its place: the same spot in the world.
    'if(T>0&&!__fhGliding&&__fhGlideOk()){__fhGliding=gen;try{const X1={x:0,y:0,z:0},qi=__fhInv(q),Gr=__fhMulQ(q0,qi),o1=org(ctr,q,h1),r1=__fhRot(Gr,o1),'
    'Gt={x:x0.translation.x-r1.x,y:x0.translation.y-r1.y,z:x0.translation.z-r1.z},D=70,n6=v=>v.toFixed(6);'
    '__fhSet("glide",Date.now()+" "+D+" "+Math.round(T)+" "+[Gt.x,Gt.y,Gt.z,Gr.w,Gr.x,Gr.y,Gr.z].map(n6).join(" "));const tw=performance.now();'
    'await __fhWait(40);if(gen!==w.m_fhGlide)return!1;const xa=w.state.xfTransform;'
    'w.setState({sParentDevice:"%(G)s",xfTransform:Object.assign({},xa,{translation:o1,rotation:q})});'
    't0=tw+D,prev=performance.now();for(;;){const now=performance.now(),k=Math.max(0,Math.min(1,(now-t0)/T)),e=1-Math.pow(1-k,3);worst=Math.max(worst,now-prev),prev=now,steps++;'
    'sizing&&__fhSetScale(w,s0+(s1-s0)*e);if(k>=1)break;await __fhWait(8)}'
    'await __fhWait(30);const xe=w.state.xfTransform,tf=Object.assign({},xe,{translation:o1,rotation:q});__fhSetScale(w,s1);'
    'w.setState({sParentDevice:"%(A)s",xfTransform:tf});f.docking.m_mapLastRelativeTransformForDockLocation.set(a.yWq.World,tf);await __fhWait(16)}'
    'finally{__fhGliding=0}}else{t0=performance.now(),prev=t0;'
    'for(;;){if(gen!==w.m_fhGlide||!__fhWorld(w))return!1;const now=performance.now(),k=T?Math.min(1,(now-t0)/T):1,e=1-Math.pow(1-k,3);worst=Math.max(worst,now-prev),prev=now,steps++;'
    'set({x:c0.x+(ctr.x-c0.x)*e,y:c0.y+(ctr.y-c0.y)*e,z:c0.z+(ctr.z-c0.z)*e},__fhSlerp(q0,q,e),s0+(s1-s0)*e,k>=1);if(k>=1)break;'
    'await new Promise((r=>setTimeout(r,8)))}}'
    'console.log("[framehome] glide: "+steps+" steps in "+Math.round(prev-t0)+" ms, longest gap "+Math.round(worst)+" ms, scale "+s0.toFixed(3)+"->"+s1.toFixed(3));'
    'if(!__fhWorld(w))return!1;w.m_fhY=__fhHeadY();w.m_fhH1=h1;return!0}'
    # your head in the anchor's space
    'function __fhHead(){try{const A=__fhA(),[h]=VRHTML.GetPose("/user/head",a.muq.Standing);if(!A||!h)return null;'
    'return VRHTML.ChangeBasis(h.xfDeviceToAbsoluteTracking,A.xfDeviceToAbsoluteTracking).translation}catch(e){return null}}'
    # whether a window (its middle c, its front facing n) can go onto a spot: the line straight out of its back meets
    # the spot (anywhere on it, or within 5 cm of its edge), and the window is within 1.5 m of where it meets it. l:
    # where it meets it, in the spot's plane; d: how far that is. held: the spot already lit up, kept while that line
    # stays within 15 cm of it, 1.8 m out (so it doesn't flicker off). Without n: straight across to the spot (50 cm).
    'function __fhHit(sp,c,n,held){const l=__fhRot(__fhInv(sp.q),__fhSub(c,sp.p)),edge=held?.15:.05;let x=l.x,y=l.y,d=Math.abs(l.z);'
    'if(n){const k=__fhRot(__fhInv(sp.q),n);if(k.z<.15)return null;const t=l.z/k.z;if(t<-.05||t>(held?1.8:1.5))return null;x=l.x-k.x*t,y=l.y-k.y*t,d=Math.abs(t)}'
    'else if(!(l.z<.5&&l.z>-.05))return null;'
    'return Math.abs(x)<=sp.w/2+edge&&Math.abs(y)<=sp.h/2+edge?{l:{x:x,y:y,z:l.z},d:d}:null}'
    # the spot it goes onto: the one lit up while it's still near it, else the nearest it can go onto, and of ones
    # about as near (5 cm), the one it's nearest the middle of (a small spot on a big one doesn't take what's aimed
    # at the big one)
    'function __fhPick(c,n,lit){if(lit&&__fhSpots.includes(lit)){const h=__fhHit(lit,c,n,!0);if(h)return{sp:lit,l:h.l,d:h.d}}'
    'let best=null;for(const sp of __fhSpots){const h=__fhHit(sp,c,n,!1);if(!h)continue;const cd=Math.hypot(h.l.x,h.l.y);'
    '(!best||h.d<best.d-.05||h.d<=best.d+.05&&cd<best.cd)&&(best={sp:sp,l:h.l,d:h.d,cd:cd})}return best}'
    # while one is carried (ten times a second): which spot it would go onto
    'function __fhTrack(){if(__fhTracking||!__fhDragOn||!__fhSpots.length)return;'
    'const w=[...__fhWins].find((w=>w.props.frame&&w.props.frame.docking.beingDragged));if(!w)return;__fhTracking=!0;'
    '__fhMeasure(w).then((m=>{if(!__fhDragOn||!m)return;const b=__fhPick(m.c,m.n,__fhTgt&&__fhTgt.w===w?__fhTgt.sp:null);__fhTgt=b?{sp:b.sp,w:w}:null,__fhTgtT=Date.now(),__fhTarget(b?b.sp.i:-1,b?__fhFit(b.sp,m,b.l):null)}))'
    '.catch((()=>{})).finally((()=>{__fhTracking=!1}))}'
    # where a window (measured m) goes on a spot (l: over where in it): sized to fit (its shape kept); on a snap zone in
    # the middle, on a plain spot where it is, kept inside. [width, height, across, up]
    'function __fhFit(sp,m,l){const fit=Math.min(sp.h,sp.w*m.h/Math.max(m.w,.01)),ww=m.w*fit/m.h,cl=(v,r)=>Math.max(-r,Math.min(r,v));'
    'return sp.snap?[ww,fit,0,0]:[ww,fit,cl(l.x,Math.max(0,(sp.w-ww)/2)),cl(l.y,Math.max(0,(sp.h-fit)/2))]}'
    'function __fhDropped(w){__fhBusy++,__fhSnap(w).catch((e=>console.warn("[framehome] snap",e))).finally((()=>{__fhBusy--}))}'
    # let go of: onto the spot that was lit up as it was let go of (else the one it's over now), the dashboard's own
    # placing waited for (1 s at most). Sized to fit the spot (its shape kept): on a snap zone in the middle, on a plain
    # spot where it was let go of, kept inside the spot.
    'async function __fhSnap(w){const t0=Date.now(),g=__fhTgt&&__fhTgt.w===w&&Date.now()-__fhTgtT<1500&&__fhSpots.includes(__fhTgt.sp)?__fhTgt.sp:null;__fhTgt=null;'
    'for(let n=0;n<40&&!__fhWorld(w);n++)await __fhWait(25);if(!__fhWorld(w))return void(g&&console.warn("[framehome] the window let go of isn\'t in the world"));'
    'const m=await __fhMeasure(w);if(!m||!__fhWorld(w))return void console.warn("[framehome] the window let go of couldn\'t be measured");let best=__fhPick(m.c,m.n,g);'
    'if(g&&(!best||best.sp!==g)){const h=__fhHit(g,m.c,null,!0);best={sp:g,l:h?h.l:{x:0,y:0,z:0}}}'
    'if(!best)return void(console.log("[framehome] let go of away from the spots ("+__fhSpots.length+")"),(__fhHasHeight(w)||Math.abs(__fhGetScale(w)-1)>.002)&&await __fhPlace(w,m.c,w.state.xfTransform.rotation,null,m));const sp=best.sp;'
    'const F=__fhFit(sp,m,best.l),ok=await __fhPlace(w,__fhAdd(sp.p,__fhRot(sp.q,{x:F[2],y:F[3],z:.01})),sp.q,F[1],m);'
    '__fhPubT=0,console.log("[framehome] "+(ok?"put on ":"couldn\'t put it on ")+(sp.snap?"a snap zone":"a spot")+" "+sp.i+" in "+(Date.now()-t0)+" ms")}' 
    'function __fhParse(raw){const out=[];for(const[i,e]of String(raw||"").split(";").entries()){const v=e.trim().split(/\\s+/).map(Number);'
    'const q=10==v.length&&v.every(isFinite)&&v[1]>0&&v[2]>0&&__fhQ(v[6],v[7],v[8],v[9]);'
    'q&&out.push({i:i,snap:!!v[0],w:v[1],h:v[2],p:{x:v[3],y:v[4],z:v[5]},q:q})}return out}'
    # The windows out in the world, for the panel's layouts. Every window docked in the world counts, whatever it's
    # parented to (measured in the anchor's space, its turn from its own edges). A measure that doesn't come back (the
    # dashboard's link to SteamVR busy, or the headset asleep) keeps the window's last good entry: a window is never
    # left out of a saved layout because one measure was late.
    'const __fhSeen=new Map;'
    'function __fhQm(r,u){const l=v=>Math.hypot(v.x,v.y,v.z)||1,R={x:r.x/l(r),y:r.y/l(r),z:r.z/l(r)};let U={x:u.x/l(u),y:u.y/l(u),z:u.z/l(u)};'
    'const d=R.x*U.x+R.y*U.y+R.z*U.z;U={x:U.x-R.x*d,y:U.y-R.y*d,z:U.z-R.z*d};U={x:U.x/l(U),y:U.y/l(U),z:U.z/l(U)};'
    'const N={x:R.y*U.z-R.z*U.y,y:R.z*U.x-R.x*U.z,z:R.x*U.y-R.y*U.x},t=R.x+U.y+N.z;let q;'
    'if(t>0){const k=2*Math.sqrt(t+1);q=[k/4,(U.z-N.y)/k,(N.x-R.z)/k,(R.y-U.x)/k]}'
    'else if(R.x>U.y&&R.x>N.z){const k=2*Math.sqrt(1+R.x-U.y-N.z);q=[(U.z-N.y)/k,k/4,(U.x+R.y)/k,(N.x+R.z)/k]}'
    'else if(U.y>N.z){const k=2*Math.sqrt(1+U.y-R.x-N.z);q=[(N.x-R.z)/k,(U.x+R.y)/k,k/4,(N.y+U.z)/k]}'
    'else{const k=2*Math.sqrt(1+N.z-R.x-U.y);q=[(R.y-U.x)/k,(N.x+R.z)/k,(N.y+U.z)/k,k/4]}return __fhQ(...q)}'
    'function __fhOut(w){const f=w.props.frame;return!!(f&&w.state.xfTransform&&w.state.xfTransform.rotation&&f.docking.dockLocation==a.yWq.World&&!f.docking.beingDragged)}'
    'function __fhPublish(force){const now=Date.now();if(!force&&now-__fhPubT<1500)return;__fhPubT=now;const ws=[...__fhWins].filter(__fhOut),r=v=>Math.round(1e3*v)/1e3;'
    'Promise.all(ws.map((w=>__fhMeasure(w).then((m=>{const f=w.props.frame;if(!f||!__fhOut(w))return null;const k=__fhKey(f);if(!k)return null;'
    'if(!m||!m.r){const old=__fhSeen.get(k);if(old)return old;if(w.state.sParentDevice!="%(A)s")return null;'
    'const x=w.state.xfTransform,q=x.rotation,h=__fhHasHeight(w)?f.size.m_fhH.get():1,up=__fhRot(q,{x:0,y:h/2,z:0});'
    'return{k:k,n:__fhName(f),c:[r(x.translation.x+up.x),r(x.translation.y+up.y),r(x.translation.z+up.z)],q:[r(q.w),r(q.x),r(q.y),r(q.z)],h:r(h)}}'
    'const q=__fhQm(m.r,m.u)||w.state.xfTransform.rotation,e={k:k,n:__fhName(f),c:[r(m.c.x),r(m.c.y),r(m.c.z)],q:[r(q.w),r(q.x),r(q.y),r(q.z)],h:r(m.h),w:r(m.w)};'
    '__fhSeen.set(k,e);return e}))))).then((list=>{'
    'const j=JSON.stringify(list.filter((e=>e&&e.k)));j!==__fhPubbed&&(__fhPubbed=j,__fhSet("windows",j))}))}'
    # (each window waited for 90 s, and 8 s more for each one before it: the panel starts games 7 s apart)
    'function __fhStart(ap){let list=[];try{list=JSON.parse(ap.slice(ap.indexOf("|")+1))}catch(e){}const now=Date.now();'
    '__fhGen++,__fhPending=(Array.isArray(list)?list:[]).filter((e=>e&&"string"==typeof e.k&&e.k&&__fhNums(e.c,3)&&__fhNums(e.q,4)&&__fhQ(...e.q)))'
    '.map(((e,i)=>({e:e,until:now+9e4+8e3*i,floated:0})));console.log("[framehome] layout: "+__fhPending.length+" windows")}'
    'function __fhDone(p){const i=__fhPending.indexOf(p);i>=0&&__fhPending.splice(i,1)}'
    'function __fhId(k){const mm=String(k).match(/(\\d{3,})$/);return mm?mm[1]:null}'
    'function __fhFind(k){const id=__fhId(k);let alt=null;for(const w of __fhWins){const f=w.props.frame;if(!f)continue;'
    'const keys=[__fhKey(f)].concat(f.associatedSummonOverlayKeys||[]);if(keys.includes(k))return w;id&&!alt&&keys.some((x=>__fhId(x)==id))&&(alt=w)}return alt}'
    # (a newer layout while this one is going: this run stops, the next poll starts the new one)
    'function __fhWork(){__fhWorking||(__fhWorking=!0,(async()=>{const g=__fhGen;for(const p of __fhPending.slice()){if(g!==__fhGen)break;const now=Date.now();'
    'if(now>p.until){__fhDone(p);continue}const w=__fhFind(p.e.k);if(!w)continue;const f=w.props.frame;'
    'if(f.docking.dockLocation!=a.yWq.World){p.floated||(p.floated=now,f.docking.SetDockLocation(a.yWq.World));continue}'
    'if(!__fhWorld(w)||now-p.floated<800)continue;const e=p.e;'
    'await __fhPlace(w,{x:e.c[0],y:e.c[1],z:e.c[2]},__fhQ(...e.q),e.h>0&&isFinite(e.h)?e.h:void 0)&&g===__fhGen&&__fhDone(p)}})()'
    '.catch((e=>console.warn("[framehome] layout",e))).finally((()=>{__fhWorking=!1})))}'
    # A self-test, run over SSH (vrcmd --set-settings-string framehome.selftest "<nonce>|<what>"), its answers in the
    # dashboard's log: "info" every window it knows and how it measures; "float <n>" window n into the world;
    # "drop <n> <spot>" window n let go of 30 cm in front of a spot (what a hand letting go of it there does).
    'let __fhTestNonce=null;'
    'function __fhLog(s){console.log("[framehome] test: "+s)}'
    'async function __fhSelfTest(cmd){const ws=[...__fhWins],v=cmd.trim().split(/\\s+/),r=x=>x&&isFinite(x)?Math.round(1e3*x)/1e3:x;'
    '__fhLog("cmd="+cmd+" windows="+ws.length+" spots="+__fhSpots.length+" anchor="+JSON.stringify(__fhA()&&__fhA().xfDeviceToAbsoluteTracking.translation)+" head="+JSON.stringify(__fhHead()));'
    'if("info"==v[0]){for(const[i,w]of ws.entries()){const f=w.props.frame,m=await __fhMeasure(w);'
    '__fhLog(i+": key="+(f&&__fhKey(f))+" name="+(f&&__fhName(f))+" dock="+(f&&f.docking.dockLocation)+" parent="+w.state.sParentDevice+" world="+__fhWorld(w)'
    '+" xf="+JSON.stringify(w.state.xfTransform&&w.state.xfTransform.translation)+" measure="+JSON.stringify(m)+" pick="+JSON.stringify(m&&__fhPick(m.c)&&__fhPick(m.c).sp.i))}'
    'for(const sp of __fhSpots)__fhLog("spot "+sp.i+" snap="+sp.snap+" "+r(sp.w)+"x"+r(sp.h)+" at "+JSON.stringify(sp.p)+" q="+JSON.stringify(sp.q));return}'
    'const w=isNaN(+v[1])?ws.find((x=>x.props.frame&&__fhKey(x.props.frame)==v[1])):ws[+v[1]];if(!w)return void __fhLog("no window "+v[1]);const f=w.props.frame;'
    # "release <n>" / "focus <n>": window n lets go of the controllers as a click away does, or takes them as a click on it
    'if("look"==v[0]){const L=__fhLook(),m=await __fhMeasure(w),q=m&&m.r&&__fhQm(m.r,m.u),e=q&&{c:[m.c.x,m.c.y,m.c.z],q:[q.w,q.x,q.y,q.z],w:m.w,h:m.h};'
    'return void __fhLog("look: head="+JSON.stringify(L)+" window="+JSON.stringify(e)+" looking="+!!(L&&e&&__fhSees(L,e))+" focus="+__fhGameIn(f)+" dashopen="+__fhGet("dashopen"))}'
    'if("release"==v[0]||"focus"==v[0]){const i=f.activePage&&f.activePage.inputFocus;if(!i)return void __fhLog("no input focus");'
    '"release"==v[0]?i.RemoveInputFocus():i.PushInputFocus();await __fhWait(800);return void __fhLog(v[0]+": focus="+__fhGameIn(f)+" gamefocus="+__fhGet("gamefocus"))}'
    # "lag <n> [seconds] [metres]": the anchor swayed by the driver (framehome.wiggle) while window n is measured over
    # and over: its middle in the anchor's space should stay still (it rides the anchor); how far it wanders is the lag.
    'if("lag"==v[0]){const secs=+v[2]||4,amp=+v[3]||.3,sp=a=>a.length?Math.round(1e3*(Math.max(...a)-Math.min(...a))):-1,base=[];'
    'for(let n=0;n<8;n++){const m=await __fhMeasure(w);m&&base.push(m.c.x)}'
    '__fhSet("wiggle",Date.now()+" "+secs+" "+amp);await __fhWait(300);const t0=performance.now(),cx=[],cz=[],ax=[];let n=0,fail=0;'
    'for(;performance.now()-t0<1e3*(secs-.5);){const m=await __fhMeasure(w),A=__fhA();n++;if(!m){fail++;continue}cx.push(m.c.x),cz.push(m.c.z),A&&ax.push(A.xfDeviceToAbsoluteTracking.translation.x)}'
    'return void __fhLog("lag "+__fhName(f)+" dock="+f.docking.dockLocation+" parent="+w.state.sParentDevice+": "+n+" measures ("+fail+" failed); anchor swayed "+sp(ax)+" mm; window in the anchor\'s space wandered x "+sp(cx)+" z "+sp(cz)+" mm (still: "+sp(base)+" mm)")}'
    'if("measure"==v[0]){const p=f&&f.activePage;__fhLog("page="+!!p+" getAnchor="+!!(p&&p.GetPanelAnchorID)+" mainPanelID="+(p&&p.mainPanelID)+" sgid="+(p&&p.mainPanelSGID));if(!p||!p.GetPanelAnchorID)return;'
    'for(const o of[a.OiK.CenterLeft,a.OiK.CenterRight,a.OiK.TopCenter,a.OiK.BottomCenter,a.OiK.BottomRight]){const id=p.GetPanelAnchorID(o),full=__fhSG(id);'
    'try{const x=await Promise.race([a.uS7.getInstance().requestSGTransform(full,0),__fhWait(2e3).then((()=>"timeout"))]);__fhLog("anchor "+o+" id="+id+" full="+full+" -> "+JSON.stringify(x))}'
    'catch(e){__fhLog("anchor "+o+" id="+id+" full="+full+" error "+e)}}return}'
    'if("float"==v[0]){f.docking.SetDockLocation(a.yWq.World);await __fhWait(1500);return void __fhLog("floated: world="+__fhWorld(w)+" parent="+w.state.sParentDevice)}'
    'if("dtrace"==v[0]){const sp=__fhSpots.find((s=>s.i==+v[2]));if(!sp)return;const m=await __fhMeasure(w);if(!m)return void __fhLog("dtrace: can\'t measure");'
    'const F=__fhFit(sp,m,{x:0,y:0,z:0}),out=[],t0=performance.now();let done=!1;__fhPlace(w,__fhAdd(sp.p,__fhRot(sp.q,{x:F[2],y:F[3],z:.01})),sp.q,F[1],m).then((()=>{done=!0}));'
    'for(let n=0;n<14&&!(done&&n>8);n++){const y=await __fhMeasure(w);y&&out.push(Math.round(performance.now()-t0)+":"+[y.c.x,y.c.y,y.c.z].map((z=>z.toFixed(2))).join(",")+" h"+y.h.toFixed(2))}'
    'return void __fhLog("dtrace "+v[2]+" want "+JSON.stringify(sp.p)+" h"+F[1].toFixed(2)+" | "+out.join(" | "))}'
    'if("drop"==v[0]){const sp=__fhSpots.find((s=>s.i==+v[2]));if(!sp)return void __fhLog("no spot "+v[2]);if(!__fhWorld(w))return void __fhLog("window "+v[1]+" isn\'t in the world");'
    'const m=await __fhMeasure(w);if(!m)return void __fhLog("can\'t measure window "+v[1]);const x=w.state.xfTransform,want=__fhAdd(sp.p,__fhRot(sp.q,{x:0,y:0,z:.15})),'
    'n=Object.assign({},x,{translation:__fhAdd(x.translation,__fhSub(want,m.c))});w.setState({xfTransform:n});await __fhWait(400);'
    'const m1=await __fhMeasure(w);__fhLog("held at "+JSON.stringify(m1&&m1.c)+" pick="+JSON.stringify(m1&&__fhPick(m1.c)&&__fhPick(m1.c).sp.i));'
    '__fhTgt=null;await __fhSnap(w);const m2=await __fhMeasure(w);__fhLog("after: "+JSON.stringify(m2)+" spot centre "+JSON.stringify(sp.p));return}'
    'if("m2"==v[0]){const p=f.activePage,A=__fhA();__fhLog("A="+JSON.stringify(A&&A.xfDeviceToAbsoluteTracking));'
    'const ids=[a.OiK.CenterLeft,a.OiK.CenterRight,a.OiK.TopCenter,a.OiK.BottomCenter].map((o=>p.GetPanelAnchorID(o)));const t0=Date.now();'
    'const xs=await Promise.all(ids.map((id=>a.uS7.getInstance().requestSGTransform(__fhSG(id),0))));__fhLog("all in "+(Date.now()-t0)+" ms");'
    'for(const x of xs){try{__fhLog("cb "+JSON.stringify(VRHTML.ChangeBasis(x,A.xfDeviceToAbsoluteTracking)))}catch(e){__fhLog("cb error "+e)}}'
    'const m=await __fhMeasure(w);return void __fhLog("measure "+JSON.stringify(m))}'
    # every spot in turn: dropped 30 cm in front of it, then where it went (its middle off the spot's by d; its up and
    # right against the spot's: 1 the same way, -1 upside down)
    'if("dropall"==v[0]){const n=v[2]?+v[2]:__fhSpots.length;for(const sp of __fhSpots.slice(0,n)){if(!__fhWorld(w)){__fhLog("window left the world");return}'
    'const m=await __fhMeasure(w);if(!m){__fhLog("spot "+sp.i+": can\'t measure");continue}const x=w.state.xfTransform,want=__fhAdd(sp.p,__fhRot(sp.q,{x:0,y:0,z:.15}));'
    '__fhPut(w,m,want,sp.q);await __fhWait(400);__fhTgt=null;await __fhSnap(w);await __fhWait(450);'
    'const p=w.props.frame.activePage,A=__fhA(),ids=[a.OiK.CenterLeft,a.OiK.CenterRight,a.OiK.TopCenter,a.OiK.BottomCenter].map((o=>p.GetPanelAnchorID(o)));'
    'const P=(await Promise.all(ids.map((id=>a.uS7.getInstance().requestSGTransform(__fhSG(id),0))))).map((t=>VRHTML.ChangeBasis(t,A.xfDeviceToAbsoluteTracking).translation));'
    'const nz=u=>{const l=Math.hypot(u.x,u.y,u.z);return{x:u.x/l,y:u.y/l,z:u.z/l}},dt=(u,v)=>u.x*v.x+u.y*v.y+u.z*v.z,rt=nz(__fhSub(P[1],P[0])),up=nz(__fhSub(P[2],P[3])),'
    'c={x:(P[0].x+P[1].x)/2,y:(P[0].y+P[1].y)/2,z:(P[0].z+P[1].z)/2},sx=__fhRot(sp.q,{x:1,y:0,z:0}),sy=__fhRot(sp.q,{x:0,y:1,z:0}),'
    'l=__fhRot(__fhInv(sp.q),__fhSub(c,sp.p)),r2=u=>Math.round(100*u)/100;'
    '__fhLog("spot "+sp.i+(sp.snap?" snap":" plain")+": in plane "+r2(l.x)+","+r2(l.y)+" out "+r2(l.z)+" size "+r2(Math.hypot(P[1].x-P[0].x,P[1].y-P[0].y,P[1].z-P[0].z))+"x"+r2(Math.hypot(P[2].x-P[3].x,P[2].y-P[3].y,P[2].z-P[3].z))'
    '+" (spot "+r2(sp.w)+"x"+r2(sp.h)+") up "+r2(dt(up,sy))+" right "+r2(dt(rt,sx))+" world-up "+r2(up.y))}return}'
    'if("hlat"==v[0]){const m0=await __fhMeasure(w),t0=performance.now();__fhHeight(w,+v[2]);let first=null,last=m0,stable=null;'
    'for(let n=0;n<60;n++){await __fhWait(20);const m=await __fhMeasure(w),t=Math.round(performance.now()-t0);if(!m)continue;'
    'if(null==first&&Math.abs(m.h-m0.h)>.002)first=t;if(null!=first&&last&&Math.abs(m.h-last.h)<.001&&Math.hypot(m.c.x-last.c.x,m.c.y-last.c.y,m.c.z-last.c.z)<.001){stable=t;last=m;break}last=m}'
    '__fhLog("hlat: from h "+(m0&&m0.h.toFixed(3))+" set "+v[2]+" first change "+first+" ms, stable "+stable+" ms, now h "+(last&&last.h.toFixed(3))+" c "+JSON.stringify(last&&last.c)+" was c "+JSON.stringify(m0&&m0.c)+" xf "+JSON.stringify(w.state.xfTransform.translation));return}'
    'if("htrace"==v[0]){const t0=performance.now(),out=[];__fhHeight(w,+v[2]);for(let n=0;n<25;n++){const m=await __fhMeasure(w);'
    'm&&out.push(Math.round(performance.now()-t0)+":"+m.h.toFixed(3)+"@"+m.c.y.toFixed(3));await __fhWait(5)}__fhLog("htrace "+v[2]+" "+out.join(" "));return}'
    'if("place"==v[0]){const hd=__fhHead()||{x:0,y:1.5,z:0};w.setState({sParentDevice:"%(A)s",xfTransform:{translation:{x:hd.x,y:hd.y-.3,z:hd.z-1},rotation:{w:1,x:0,y:0,z:0},scale:{x:1,y:1,z:1}}});'
    'await __fhWait(500);return void __fhLog("placed: world="+__fhWorld(w))}'
    'if("scale"==v[0]){const m0=await __fhMeasure(w),sc=+v[2]||1;__fhSetScale(w,sc);await __fhWait(600);'
    'const m1=await __fhMeasure(w);return void __fhLog("scale "+sc+": h "+(m0&&m0.h.toFixed(3))+" -> "+(m1&&m1.h.toFixed(3))+" page scale now "+__fhGetScale(w))}'
    'if("mloop"==v[0]){let bad=0;for(let n=0;n<20;n++){const m=await __fhMeasure(w);m||bad++;await __fhWait(150)}return void __fhLog("mloop: "+bad+" of 20 failed")}'
    '__fhLog("unknown")}'
    'function __fhPoll(){try{const tn=__fhGet("selftest");null==__fhTestNonce?__fhTestNonce=tn||"":tn&&tn!==__fhTestNonce&&(__fhTestNonce=tn,__fhSelfTest(String(tn).slice(String(tn).indexOf("|")+1)).catch((e=>__fhLog("failed "+e+" "+(e&&e.stack)))));'
    'const raw=__fhGet("spots");raw!==__fhSpotsRaw&&(__fhSpotsRaw=raw,__fhSpots=__fhParse(raw),console.log("[framehome] app spots: "+__fhSpots.length));'
    '__fhDragOn&&![...__fhWins].some((w=>w.props.frame&&w.props.frame.docking.beingDragged))&&__fhDrag(!1);'
    'const ap=__fhGet("apply");null==__fhNonce?__fhNonce=ap||"":ap&&ap!==__fhNonce&&(__fhNonce=ap,__fhStart(String(ap)));'
    '__fhPending.length&&__fhWork();__fhBusy||__fhDragOn||__fhPublish()}catch(e){console.warn("[framehome] poll",e)}}'
    # Clicking away: the trigger pulled while pointing at none of the windows in the world takes the controllers back
    # from the window that has them (SteamVR gives a clicked window the controllers until something else is clicked).
    # The controllers' buttons come straight from SteamVR's input server; where the laser points is the hand's aim
    # (its tip pose where SteamVR has one, else the hand's pose tried tilted 0 to 60 degrees down: a window anywhere
    # near any of those counts as pointed at, so only a click well clear of every window lets go).
    'const __fhInSt={};let __fhInMb=null,__fhInLogged=!1;'
    'function __fhInputInit(){if(__fhInMb||!a._nH||!a.mXc)return;try{const mb=new a._nH;__fhInMb=mb;mb.RegisterHandler("update_component_states",__fhInput);'
    'mb.Init("framehome_input").then((()=>{for(const d of["/user/hand/left","/user/hand/right"])mb.SendMessage(a.mXc,{type:"request_input_state_updates",device_path:d,returnAddress:mb.name})}))'
    '.catch((e=>console.warn("[framehome] input",e)))}catch(e){console.warn("[framehome] input",e)}}'
    'function __fhInput(e){const c=e&&e.components;if(!c||!e.device)return;const st=__fhInSt[e.device]||(__fhInSt[e.device]={}),was=!!st.down;'
    'for(const k in c)if("/input/trigger/click"==k||"/input/trigger/value"==k){"/input/trigger/click"==k?st.click=!!c[k]:st.v=+c[k];__fhInLogged||(__fhInLogged=!0,console.log("[framehome] trigger seen: "+k))}'
    'st.down=!!st.click||(st.v||0)>.85;st.down&&!was&&__fhClicked(e.device)}'
    'function __fhAim(d){const A=__fhA();if(!A)return null;for(const p of[d+"/pose/tip",d]){try{const[x]=VRHTML.GetPose(p,a.muq.Standing);'
    'if(x&&x.bPoseIsValid)return{x:VRHTML.ChangeBasis(x.xfDeviceToAbsoluteTracking,A.xfDeviceToAbsoluteTracking),tip:p!==d}}catch(e){}}return null}'
    'function __fhNear(o,dir,e){const q=__fhQ(...e.q);if(!q)return!1;const c={x:e.c[0],y:e.c[1],z:e.c[2]},n=__fhRot(q,{x:0,y:0,z:1}),dn=dir.x*n.x+dir.y*n.y+dir.z*n.z;'
    'if(Math.abs(dn)<1e-4)return!1;const t=((c.x-o.x)*n.x+(c.y-o.y)*n.y+(c.z-o.z)*n.z)/dn;if(t<0)return!1;'
    'const l=__fhRot(__fhInv(q),__fhSub({x:o.x+dir.x*t,y:o.y+dir.y*t,z:o.z+dir.z*t},c)),m=.2+.1*Math.max(e.w||e.h,e.h);'
    'return Math.abs(l.x)<=(e.w||1.6*e.h)/2+m&&Math.abs(l.y)<=e.h/2+m}'
    # A theater screen counts too: clicking away from a game's theater screen lets go of it as from a window in the world
    # (it's measured at the click: theater screens aren't in the windows Frame Home is told about).
    'function __fhThOut(w){const f=w.props.frame;return!!(f&&w.state.xfTransform&&f.docking.dockLocation==a.yWq.Theater&&!f.docking.beingDragged)}'
    'function __fhClicked(d){const held=[...__fhWins].filter((w=>{const f=w.props.frame,p=f&&f.activePage;return(__fhOut(w)||__fhThOut(w))&&p&&p.inputFocus&&p.inputFocus.mainPanelHasFocus}));'
    'if(!held.length||__fhDragOn)return;if([...__fhWins].some((w=>{const p=w.props.frame&&w.props.frame.activePage;return p&&p.keyboard&&p.keyboard.isKeyboardVisible})))return;'
    'const aim=__fhAim(d);if(!aim)return;const o=aim.x.translation,rq=aim.x.rotation,ws=[...__fhSeen.values()];'
    'const th=[...__fhWins].filter(__fhThOut);'
    'Promise.all(th.map((w=>__fhMeasure(w).then((m=>{const q=m&&m.r&&__fhQm(m.r,m.u);return q?{c:[m.c.x,m.c.y,m.c.z],q:[q.w,q.x,q.y,q.z],w:m.w,h:m.h}:null}),(()=>null))))).then((ts=>{'
    'if(ts.some((t=>!t)))return;const all=ws.concat(ts);'   # (a theater screen that couldn't be measured: kept, as if clicked on)
    'const tilts=aim.tip?[0]:[0,-15,-30,-45,-60];for(const t of tilts){const r=t*Math.PI/360,q={w:Math.cos(r),x:Math.sin(r),y:0,z:0},'
    'dir=__fhRot(rq,__fhRot(q,{x:0,y:0,z:-1}));if(all.some((e=>__fhNear(o,dir,e))))return}'
    # (and what the click did: a window or menu it landed on takes the controllers itself; only if the held one still
    # has them a moment later is it let go of)
    'setTimeout((()=>{for(const w of held){const p=w.props.frame&&w.props.frame.activePage;if(p&&p.inputFocus&&p.inputFocus.mainPanelHasFocus){'
    'p.inputFocus.RemoveInputFocus();console.log("[framehome] clicked away: "+__fhName(w.props.frame)+" lets go of the controllers")}}}),200)}))}'
    '__fhInputInit();'
    # A game's theater screen up or not, for Frame Home to dim the room as SteamVR dims Aurora (framehome.theater)
    # and a game holding the controllers (its window clicked into: SteamVR gives it the gamepad), for Frame Home's sticks
    # to stop walking you meanwhile (framehome.gamefocus); clicking away gives them back (__fhClicked)
    # (only the game's own panel having focus counts: its controls bar taking focus doesn't give the game the controllers.
    # Let go of here (looked or clicked away): walking at once; lost otherwise: after 0.12 s, so a flicker never walks you)
    #
    # Settings > Game controls (framehome.gamecontrols): 0 Look, 1 Click + look, 2 Click, 3 Off.
    # Look: a game window you look away from (for 0.2 s, the Steam menu closed) lets go of the controllers, and takes them
    # back when you look at it again (0.1 s). Click + look: only the letting go. Click and Off: looking does nothing, if nothing else was clicked meanwhile. Your head's line of sight
    # against the window, in the anchor's space: a window in the world from the windows already measured, a theater
    # screen measured twice a second (it isn't among those).
    'function __fhGameIn(f){const p=f&&f.activePage,i=p&&p.inputFocus;return!!(i&&i.supportsGamepadFocus&&i.mainPanelHasFocus)}'
    # (looked at from the front only: your head on the side the picture faces, +z of the window; its back isn't it)
    'function __fhSees(L,e){const q=__fhQ(...e.q);if(!q)return!1;const n=__fhRot(q,{x:0,y:0,z:1});'
    'return(L.o.x-e.c[0])*n.x+(L.o.y-e.c[1])*n.y+(L.o.z-e.c[2])*n.z>0&&__fhNear(L.o,L.d,e)}'
    'function __fhLook(){const A=__fhA();if(!A)return null;try{const[h]=VRHTML.GetPose("/user/head",a.muq.Standing);if(!h||!h.bPoseIsValid)return null;'
    'const x=VRHTML.ChangeBasis(h.xfDeviceToAbsoluteTracking,A.xfDeviceToAbsoluteTracking);return{o:x.translation,d:__fhRot(x.rotation,{x:0,y:0,z:-1})}}catch(e){return null}}'
    'let __fhLA=null,__fhLT=0,__fhThBusy=!1,__fhThAt=0,__fhFN=null;const __fhThE=new Map;'
    # (a theater screen measured twice a second while there is one; a window in the world as last measured)
    'function __fhThRefresh(now){if(__fhThBusy||now-__fhThAt<500)return;const w=[...__fhWins].find(__fhThOut);if(!w)return;const k=__fhKey(w.props.frame);if(!k)return;'
    '__fhThBusy=!0,__fhThAt=now;__fhMeasure(w).then((m=>{const q=m&&m.r&&__fhQm(m.r,m.u);q&&__fhThE.set(k,{c:[m.c.x,m.c.y,m.c.z],q:[q.w,q.x,q.y,q.z],w:m.w,h:m.h})}),(()=>0)).then((()=>{__fhThBusy=!1}))}'
    'function __fhEntry(w){const f=w.props.frame,k=f&&__fhKey(f);return k?__fhOut(w)?__fhSeen.get(k):__fhThOut(w)?__fhThE.get(k):null:null}'
    'function __fhHasMain(w){const p=w.props.frame&&w.props.frame.activePage;return!!(p&&p.inputFocus&&p.inputFocus.mainPanelHasFocus)}'
    # Both sticks clicked (Frame Home asks, framehome.focus): the window you look at, from the front, takes the controllers
    # (the nearest, if more than one is in your line of sight); looking at nothing, or at the window that has them, lets
    # them go. framehome.focusdone says whether it did either ("<ask>|1"), for Frame Home's buzz: no buzz, nothing done.
    'function __fhFocusAsk(){const n=__fhGet("focus");if(null==__fhFN)return void(__fhFN=n||"");if(!n||n===__fhFN)return;__fhFN=n;'
    'const done=d=>__fhSet("focusdone",n+"|"+(d?1:0));if(3==__fhMode())return void done(!1);const L=__fhLook();if(!L)return void(done(!1),console.log("[framehome] focus: no head pose"));let hit=null,best=1e9;'
    'for(const w of __fhWins){const e=__fhEntry(w);if(!e||!__fhSees(L,e))continue;const d=Math.hypot(e.c[0]-L.o.x,e.c[1]-L.o.y,e.c[2]-L.o.z);d<best&&(best=d,hit=w)}'
    'const held=[...__fhWins].filter(__fhHasMain);__fhLA=null,__fhLT=0;'
    'if(hit&&!held.includes(hit)){const i=hit.props.frame.activePage&&hit.props.frame.activePage.inputFocus;i&&i.PushInputFocus();done(!!i);console.log("[framehome] focus: "+__fhName(hit.props.frame)+" (looked at)");return}'
    'for(const w of held)w.props.frame.activePage.inputFocus.RemoveInputFocus();done(held.length>0);if(!held.length)return void console.log("[framehome] focus: nothing looked at, nothing to let go of");'
    '__fhGFnow=!0;console.log("[framehome] focus: none, back to walking"+(hit?" (clicked again on "+__fhName(hit.props.frame)+")":""))}'
    'function __fhMode(){const m=+__fhGet("gamecontrols");return m>=0&&m<=3?m:0}'
    'function __fhGaze(now){const mode=__fhMode();if(mode>=2||"1"==__fhGet("dashopen"))return void(__fhLT=0);const L=__fhLook();if(!L)return void(__fhLT=0);let gw=null,on=!1;'
    'for(const w of __fhWins){const f=w.props.frame,i=f&&f.activePage&&f.activePage.inputFocus;if(!i||!i.supportsGamepadFocus||!(__fhOut(w)||__fhThOut(w)))continue;'
    'if(i.mainPanelHasFocus){gw=w,on=!0;break}__fhLA&&__fhKey(f)===__fhLA&&(gw=w)}if(!gw)return void(__fhLA=null,__fhLT=0);'
    'const f=gw.props.frame,k=__fhKey(f),e=__fhEntry(gw);'
    'if(!e)return void(__fhLT=0);const look=__fhSees(L,e),want=on?!look:0==mode&&look&&__fhLA===k;if(!want)return void(__fhLT=0);'
    'if(!__fhLT)return void(__fhLT=now);if(now-__fhLT<(on?200:100))return;__fhLT=0;const i=f.activePage.inputFocus;'
    'if(on){i.RemoveInputFocus(),__fhLA=k,__fhGFnow=!0,console.log("[framehome] looked away: "+__fhName(f)+" lets go of the controllers");return}'
    'if([...__fhWins].some((w=>{const p=w.props.frame&&w.props.frame.activePage;return p&&p.inputFocus&&p.inputFocus.mainPanelHasFocus})))return void(__fhLA=null);'
    'i.PushInputFocus(),__fhLA=null,console.log("[framehome] looked back: "+__fhName(f)+" takes the controllers")}'
    'let __fhTheater=null,__fhGF=null,__fhGFoff=0,__fhGFnow=!1;function __fhTheaterPoll(){try{const t=!!C.JJ.isTheaterMode;if(t!==__fhTheater){__fhTheater=t;__fhSet("theater",t?"1":"0");console.log("[framehome] theater "+t)}}catch(e){}'
    'const now=Date.now();try{__fhThRefresh(now),__fhFocusAsk(),__fhGaze(now)}catch(e){console.warn("[framehome] gaze",e)}'
    'try{let g="";for(const w of __fhWins){const f=w.props.frame;if(__fhGameIn(f)){g=__fhName(f)||"a game";break}}'
    'if(g)__fhGFoff=0,__fhGFnow=!1;else if(__fhGF&&!__fhGFnow){if(!__fhGFoff)__fhGFoff=now;if(now-__fhGFoff<120)return}__fhGFnow=!1;'
    'if(g!==__fhGF){__fhGF=g;__fhSet("gamefocus",g?"1":"0");console.log("[framehome] controllers: "+(g?g+" has them":"back to walking"))}}catch(e){}}'
    'setInterval(__fhTheaterPoll,50);'
    '__fhSet("drag",!1),__fhSet("target","-1"),__fhSet("gamefocus","0");setInterval(__fhPoll,500);setInterval(__fhTrack,100);'   # (a dashboard that restarted mid-carry left it on)
)

# The windows' own code, after EDITS: each window known to the helpers; carrying one and letting go of it.
WINDOW_EDITS = [
    ('setTimeout((()=>{const p=__fhA();console.log("[framehome] world anchor "',
     FH_HELPERS % {'A': ANCHOR, 'G': GLIDE} + 'setTimeout((()=>{const p=__fhA();console.log("[framehome] world anchor "'),
    ('componentDidMount(){const e=this.props.frame;this.m_NudgeReactionHandle',
     'componentDidMount(){__fhWins.add(this);const e=this.props.frame;this.m_NudgeReactionHandle'),
    ('componentWillUnmount(){var e,t,r,n;null===(e=this.m_NudgeReactionHandle)',
     'componentWillUnmount(){__fhWins.delete(this);var e,t,r,n;null===(e=this.m_NudgeReactionHandle)'),
    ('e.docking&&e.docking.SetJustFloatedFromDashboard(!1)}renderTheaterFrame',
     'e.docking&&e.docking.SetJustFloatedFromDashboard(!1),__fhDrag(!1),t==a.yWq.World&&__fhDropped(this)}renderTheaterFrame'),
]

# systemui.js: a frame's main panel height, settable (a snap zone's size; a layout's): an observable each frame's size
# keeps, used while it's in the world.
THEATER_EDITS = [
    # The theater screen drawn as floating windows are (hung from the anchor, placed by the compositor every frame);
    # it stays a theater screen (its size, curve, place and the room dimming): SteamVR's own theater layout trailed
    # the world as you walked and swam as you turned your head.
    ('render(){return this.props.frame&&this.state.xfTransform?this.props.frame.docking.dockLocation==a.yWq.Theater?this.renderTheaterFrame():this.renderFloatingFrame():null}',
     'render(){return this.props.frame&&this.state.xfTransform?this.props.frame.docking.dockLocation==a.yWq.Theater&&!this.state.sParentDevice?this.renderTheaterFrame():this.renderFloatingFrame():null}'),
    # A game's theater screen goes where SteamVR puts it, but in the world: it doesn't follow you as you walk.
    ('case a.yWq.Theater:const e=yt(this.props.frame);e&&this.setState({xfTransform:e})}}requestDashboardSnapTransform',
     'case a.yWq.Theater:const e=__fhTh(yt(this.props.frame));e&&this.setState({xfTransform:e,sParentDevice:St(a.yWq.Theater)})}}requestDashboardSnapTransform'),
    ('===a.yWq.Theater){const e=yt(this.props.frame);e&&this.setState({xfTransform:e})}}),100)',
     '===a.yWq.Theater){const e=__fhTh(yt(this.props.frame));e&&this.setState({xfTransform:e,sParentDevice:St(a.yWq.Theater)})}}),100)'),
    # and hangs from the anchor as floating windows do (parent_path), not through transform_path, which trailed the
    # anchor a frame or more as you walked: the screen lagged behind the world.
]

SIZE_EDITS = [
    ('this.componentName="size",this.defaultComponentProps={allowResizing:2},(0,i.makeObservable)(this)}',
     'this.componentName="size",this.defaultComponentProps={allowResizing:2},(0,i.makeObservable)(this),this.m_fhH=i.observable.box(null),this.m_fhScale=i.observable.box(null)}'),
    # and its scale in the world, settable: a spot's size given as a scale (only a number in a transform, nothing laid
    # out again, so a window grows and shrinks smoothly as it slides onto a spot)
    ('case l.yWq.LeftHand:case l.yWq.RightHand:return.5;default:return 1}}get resizingDisplacementFactor',
     'case l.yWq.LeftHand:case l.yWq.RightHand:return.5;default:{const fs=this.m_fhScale&&this.m_fhScale.get();return null!=fs&&this.frame.docking.visualDockLocation==l.yWq.World?fs:1}}}get resizingDisplacementFactor'),
    # Windows can be made bigger than SteamVR's limit (2x) by their resize handle.
    ('resize_scale_min:y.Ul,resize_scale_max:y.mB,', 'resize_scale_min:y.Ul,resize_scale_max:Math.max(y.mB,6),'),
    ('get mainPanelHeightOverride(){return this.frame.docking.visualDockLocation==l.yWq.Theater?2:',
     'get mainPanelHeightOverride(){const fh=this.m_fhH&&this.m_fhH.get();if(null!=fh&&this.frame.docking.visualDockLocation==l.yWq.World)return fh;'
     'return this.frame.docking.visualDockLocation==l.yWq.Theater?2:'),
]

def mounted(path):
    return subprocess.run(['mountpoint', '-q', path]).returncode == 0

def unmount_all():
    for f in glob.glob(DASH + '/*.js'):
        while mounted(f): subprocess.run(['umount', f], check=True)

def loaded_scripts():
    """The dashboard's scripts, as systemui.html loads them (other copies of the same code sit unused beside them)."""
    import re
    html = open(os.path.join(DASH, 'systemui.html'), encoding='utf-8').read()
    names = [m.split('?')[0] for m in re.findall(r'src="([^"]+\.js[^"]*)"', html)]
    return [os.path.join(DASH, n) for n in names if '/' not in n and os.path.exists(os.path.join(DASH, n))]

def patched(text, edits, what):
    for old, new in edits:
        n = text.count(old)
        if n != 1: return None, 'this SteamVR %s differs (%d matches for %r...)' % (what, n, old[:60])
        text = text.replace(old, new)
    return text, None

# Writeback in small steps: by default the kernel lets ~3 GB of a game download pile up unwritten and then writes it in
# one go, and the headset's tracking, saving its map to the same disk, waits behind it (the world hitches while a game
# installs). Set at every boot with the patch (/proc only: nothing in /etc); restore puts the kernel's ratios back.
WRITEBACK = {'vm/dirty_background_bytes': '67108864', 'vm/dirty_bytes': '268435456'}
WRITEBACK_DEFAULT = {'vm/dirty_background_ratio': '10', 'vm/dirty_ratio': '20'}

def writeback(values):
    for key, value in values.items():
        try:
            with open('/proc/sys/' + key, 'w') as f: f.write(value)
        except OSError as e: print('patch: %s not set (%s)' % (key, e))

def apply():
    unmount_all()
    writeback(WRITEBACK)
    scripts = loaded_scripts()
    windows = next((f for f in scripts if 'endFloatingWindowMoveInternal' in open(f, encoding='utf-8').read()), None)
    if not windows: sys.exit('patch: no SteamVR dashboard script with floating windows found')
    text, err = patched(open(windows, encoding='utf-8').read(), EDITS + WINDOW_EDITS + THEATER_EDITS, 'dashboard')
    if err: sys.exit('patch: %s; left as it is' % err)
    out = [(windows, text)]
    # the window sizes: without them app spots still place windows, snap zones just don't size them
    sizes = next((f for f in scripts if 'get mainPanelHeightOverride(){' in open(f, encoding='utf-8').read()), None)
    if sizes:
        t2, err = patched(open(sizes, encoding='utf-8').read(), SIZE_EDITS, 'dashboard (window sizes)')
        if err: print('patch: %s; snap zones won\'t size windows' % err)
        else: out.append((sizes, t2))
    else: print('patch: no window size code found; snap zones won\'t size windows')
    os.makedirs(OUT, exist_ok=True)
    for old in glob.glob(OUT + '/*.js'): os.remove(old)
    for target, content in out:
        copy = os.path.join(OUT, os.path.basename(target))
        with open(copy, 'w', encoding='utf-8') as o: o.write(content)
        os.chmod(copy, 0o644)
        subprocess.run(['mount', '--bind', '-o', 'ro', copy, target], check=True)
        print('patch: SteamVR dashboard patched (%s)' % target)

def install():
    with open(UNIT, 'w') as u:
        u.write('[Unit]\nDescription=Frame Home: SteamVR float-in-world windows stay put in the world\n'
                'RequiresMountsFor=%s /opt\nAfter=local-fs.target\n\n[Service]\nType=oneshot\nRemainAfterExit=yes\n'
                'ExecStart=/usr/bin/python3 %s apply\nExecStop=/usr/bin/python3 %s unmount\n\n[Install]\nWantedBy=multi-user.target\n'
                % (HOME, os.path.join(HOME, 'patch-steamvr-dashboard.py'), os.path.join(HOME, 'patch-steamvr-dashboard.py')))
    subprocess.run(['systemctl', 'daemon-reload'], check=True)
    subprocess.run(['systemctl', 'enable', 'framehome-dashboard.service'], check=True)
    apply()

mode = sys.argv[1] if len(sys.argv) > 1 else 'install'
if mode == 'apply': apply()
elif mode == 'unmount': unmount_all()
elif mode == 'restore':
    unmount_all()
    writeback(WRITEBACK_DEFAULT)
    if os.path.exists(UNIT):
        subprocess.run(['systemctl', 'disable', 'framehome-dashboard.service'])
        os.remove(UNIT); subprocess.run(['systemctl', 'daemon-reload'])
    print('patch: SteamVR dashboard is its own again')
elif mode == 'install': install()
else:
    print(__doc__)
    sys.exit(2)
