#pragma once

// GLSL ES 3.00, shared by the renderer without a display (egl.cpp) and the canvas in the browser, which gets
// these texts from the WebAssembly module. tests/unit/test_render.cpp compiles all of them.
namespace chora::render::shaders {

// Triangles in output pixels, y down.
inline constexpr const char* kFlatVertex = R"(#version 300 es
precision highp float;
in vec3 p;
in vec4 c;
uniform vec2 s;
flat out vec4 v;
void main(){gl_Position=vec4(p.x*s.x-1.0,1.0-p.y*s.y,p.z*2.0-1.0,1.0);v=c;})";
inline constexpr const char* kFlatFragment = R"(#version 300 es
precision highp float;
flat in vec4 v;
out vec4 o;
void main(){o=v;})";

// The view: world position w appears at (w - view.xy) * view.zw in pixels from the middle; `half_size` is half the canvas.
// Node values live in textures of 2,048 columns, so that an edge can look up both of its ends.
inline constexpr const char* kNodeVertex = R"(#version 300 es
precision highp float;
uniform highp sampler2D positions;
uniform highp sampler2D styles; // radius in pixels, palette slot, strength 0..1, ring
uniform vec4 view;
uniform vec2 half_size;
uniform float scale;
out vec2 at;
flat out vec4 style;
flat out float radius;
void main(){
  ivec2 t=ivec2(gl_InstanceID&2047,gl_InstanceID>>11);
  style=texelFetch(styles,t,0);
  radius=max(style.x*scale,0.75)+style.w*3.0;
  vec2 corner=vec2(float(gl_VertexID&1),float(gl_VertexID>>1))*2.0-1.0;
  at=corner*(radius+1.0);
  vec2 p=((texelFetch(positions,t,0).xy-view.xy)*view.zw+at)/half_size;
  gl_Position=style.x>0.0?vec4(p,0.0,1.0):vec4(2.0,2.0,2.0,1.0);
})";
inline constexpr const char* kNodeFragment = R"(#version 300 es
precision highp float;
uniform vec3 palette[8];
uniform vec3 paper;
uniform vec3 ink;
in vec2 at;
flat in vec4 style;
flat in float radius;
out vec4 o;
void main(){
  float d=length(at);
  float cover=clamp(radius+0.5-d,0.0,1.0);
  if(cover<=0.0)discard;
  vec3 c=mix(paper,palette[int(style.y)&7],style.z);
  if(style.w>0.0)c=mix(c,ink,clamp(d-(radius-2.5),0.0,1.0));
  o=vec4(c*cover,cover);
})";

inline constexpr const char* kEdgeVertex = R"(#version 300 es
precision highp float;
precision highp int;
layout(location=0) in uvec2 ends;
uniform highp sampler2D positions;
uniform highp sampler2D styles;
uniform vec4 view;
uniform vec2 half_size;
uniform float width;
flat out float strength;
vec2 place(uint i){return (texelFetch(positions,ivec2(int(i&2047u),int(i>>11u)),0).xy-view.xy)*view.zw;}
vec4 look(uint i){return texelFetch(styles,ivec2(int(i&2047u),int(i>>11u)),0);}
void main(){
  vec2 a=place(ends.x),b=place(ends.y),d=b-a;
  vec4 sa=look(ends.x),sb=look(ends.y);
  float n=length(d);
  vec2 side=n>1e-6?vec2(-d.y,d.x)/n:vec2(0.0);
  vec2 p=((gl_VertexID&1)==0?a:b)+side*(float(gl_VertexID>>1)-0.5)*width;
  strength=min(sa.z,sb.z);
  gl_Position=sa.x>0.0&&sb.x>0.0?vec4(p/half_size,0.0,1.0):vec4(2.0,2.0,2.0,1.0);
})";
inline constexpr const char* kEdgeFragment = R"(#version 300 es
precision highp float;
uniform vec4 colour;
flat in float strength;
out vec4 o;
void main(){float a=colour.a*strength;o=vec4(colour.rgb*a,a);})";

// Text: one instance for each letter, from a texture with 16 x 16 letters.
inline constexpr const char* kGlyphVertex = R"(#version 300 es
precision highp float;
layout(location=0) in vec4 place; // world x and y, then the offset in pixels
layout(location=1) in float letter;
uniform vec4 view;
uniform vec2 half_size;
uniform vec2 cell;
out vec2 uv;
void main(){
  vec2 corner=vec2(float(gl_VertexID&1),float(gl_VertexID>>1));
  vec2 p=(place.xy-view.xy)*view.zw+place.zw+corner*cell*vec2(1.0,-1.0);
  uv=(vec2(mod(letter,16.0),floor(letter/16.0))+corner)/16.0;
  gl_Position=vec4(p/half_size,0.0,1.0);
})";
inline constexpr const char* kGlyphFragment = R"(#version 300 es
precision highp float;
uniform sampler2D letters;
uniform vec3 ink;
uniform vec3 paper;
uniform float halo; // 1 draws the halo too, 0 the letter alone: a second time, on top of the halo of its neighbour
in vec2 uv;
out vec4 o;
void main(){vec2 t=texture(letters,uv).rg;float a=max(t.r,t.g*halo);o=vec4(mix(paper*a,ink*a,t.r/max(a,1e-3)),a);})";

// A layer of a field; `range` is the low end and 1/(high - low); centred fields have two colours around zero.
inline constexpr const char* kHeatVertex = R"(#version 300 es
precision highp float;
uniform vec4 view;
uniform vec2 half_size;
uniform vec2 extent;
out vec2 uv;
void main(){
  uv=vec2(float(gl_VertexID&1),float(gl_VertexID>>1));
  gl_Position=vec4((uv*extent-view.xy)*view.zw/half_size,0.0,1.0);
})";
inline constexpr const char* kHeatFragment = R"(#version 300 es
precision highp float;
uniform highp sampler2D cells;
uniform vec2 range;
uniform bool centred;
in vec2 uv;
out vec4 o;
const vec3 kLow=vec3(0.80,0.89,0.99),kMid=vec3(0.20,0.55,0.93),kHigh=vec3(0.05,0.24,0.49);
const vec3 kCold=vec3(0.09,0.34,0.67),kZero=vec3(0.94),kHot=vec3(0.76,0.18,0.19);
void main(){
  ivec2 n=textureSize(cells,0);
  float t=clamp((texelFetch(cells,min(ivec2(uv*vec2(n)),n-1),0).r-range.x)*range.y,0.0,1.0);
  vec3 c=centred?(t<0.5?mix(kCold,kZero,2.0*t):mix(kZero,kHot,2.0*t-1.0)):(t<0.5?mix(kLow,kMid,2.0*t):mix(kMid,kHigh,2.0*t-1.0));
  o=vec4(c,1.0);
})";

// A series: one instance for each pair of neighbouring points, both read from a texture of 2,048 columns.
// `first` is the first point to draw; `window` is the first tick shown, 1/ticks shown, low, 1/(high - low).
inline constexpr const char* kSeriesVertex = R"(#version 300 es
precision highp float;
uniform highp sampler2D points; // low and high of the values that fall on this point
uniform int first;
uniform float every;
uniform vec4 window;
uniform vec4 box; // of the plot in pixels: left, bottom, width, height
uniform vec2 half_size;
uniform float width;
vec2 at(int i,bool top){
  vec2 v=texelFetch(points,ivec2(i&2047,i>>11),0).rg;
  return box.xy+vec2((float(i)*every-window.x)*window.y,((top?v.y:v.x)-window.z)*window.w)*box.zw;
}
void main(){
  int i=first+gl_InstanceID;
  bool right=(gl_VertexID&1)==1,top=(gl_VertexID>>1)==1;
  vec2 low=at(right?i+1:i,false),high=at(right?i+1:i,true);
  vec2 a=at(i,true),b=at(i+1,true),d=b-a;
  float n=length(d);
  vec2 along=n>1e-6?d/n:vec2(1.0,0.0);
  // A band of low to high grows up and down; a plain line gets its width across its direction, so steep parts stay whole.
  vec2 across=high.y-low.y>width?vec2(0.0,1.0):vec2(-along.y,along.x);
  vec2 p=(top?high+0.5*width*across:low-0.5*width*across)+(right?0.25:-0.25)*width*along;
  gl_Position=vec4(p/half_size-1.0,0.0,1.0);
})";
inline constexpr const char* kSeriesFragment = R"(#version 300 es
precision highp float;
uniform vec4 colour;
out vec4 o;
void main(){o=vec4(colour.rgb*colour.a,colour.a);})";

struct Source {
    const char* name;
    const char* vertex;
    const char* fragment;
};
inline constexpr Source kAll[] = {
    {"flat", kFlatVertex, kFlatFragment}, {"node", kNodeVertex, kNodeFragment},   {"edge", kEdgeVertex, kEdgeFragment},
    {"glyph", kGlyphVertex, kGlyphFragment}, {"heat", kHeatVertex, kHeatFragment}, {"series", kSeriesVertex, kSeriesFragment},
};

} // namespace chora::render::shaders
