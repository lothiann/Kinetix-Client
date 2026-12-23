#ifdef TW_VULKAN
layout(location = 0) in vec2 vUv;
layout(push_constant) uniform ScreenParams
{
	vec4 uParams[5];
};
#else
in vec2 vUv;
uniform vec4 uParams[5];
#endif
layout(location = 0) out vec4 outColor;

float sq(float x)
{
	return x * x;
}

// Peaks uses the same layer coordinates and shading for direct rendering
// and for compositing cached heights. The sky drifts less than the ridges.
const int PEAK_LAYERS = 5;
vec2 skyOrigin(vec2 center)
{
	return vec2(0.29*sin(0.31*center.x), center.y/3.0);
}

vec2 cachedSkyOrigin(vec2 center, vec2 size, float span)
{
	// Align the distant clouds and stars independently of the faster ridges.
	return round(skyOrigin(center)*size/span)*span/size;
}

float peakLighting(float x, float sunSize)
{
	return exp(-sq((x-0.195)/0.496))*min(1.0,sunSize);
}

float peakSpeed(int layer)
{
	return 0.2 + 0.2*float(layer);
}

vec3 mountain(vec3 color, int layer, float depth, float pixel, float sunLight)
{
	vec3 sky = uParams[2].rgb;
	vec3 sunset = uParams[3].rgb;
	vec3 shades[PEAK_LAYERS] = vec3[PEAK_LAYERS](
		mix(sunset,sky,vec3(0.21,0.16,0.36)), mix(sunset,sky,vec3(0.43,0.48,0.36)),
		mix(sunset,sky,vec3(0.72,0.86,0.64)), mix(sunset,sky,vec3(0.95,1.0,0.95)), sky*vec3(0.32,0.38,0.48));
	vec3 shade = shades[layer] + vec3(0.27,0.075,0.014)*sunLight*(1.0-0.23*float(layer));
	shade += vec3(0.218,0.087,0.16)*clamp(depth*5.0,0.0,1.0)*(1.0-0.25*float(layer));
	return mix(color,shade,smoothstep(-pixel,pixel,depth));
}

#ifdef TW_BACKGROUND
// Mode, phase and pattern size. The next vector holds brightness, two style
// controls and cache height. Palette entries also carry the world view.
vec3 liquid(vec2 pos, float t, float waves, vec3 violet, vec3 cyan, vec3 pink)
{
	float x = pos.x;
	float y = pos.y;
	float u = x + waves * (0.19 * sin(3.62*y + 0.65*cos(4.7*x+t) + t) + 0.115*sin(3.0*y+1.9*x-t));
	float v = y + waves * 0.21 * sin(3.0*u + 0.35*cos(1.4*y-t) + 0.52*sin(t));
	float angle = 2.9*u - 3.8*v + 1.14*cos(4.2*v + 0.6*sin(t));
	u += waves * (0.10*cos(angle+0.6*t) + 0.06*sin(6.5*v-t));
	v += waves * (0.111*sin(4.9*u+2.42*v+0.86*cos(t)) + 0.046*sin(6.1*v+3.3*u+t));
	float r = sqrt(sq(u+0.23) + 1.56*sq(v-0.07) + 0.02);
	float f = 2.75*v + 0.5*u + 0.34*cos(3.2*r+1.7*u-1.9*v+t) + 0.13*sin(6.0*u+3.0*v-t);
	f += 0.12*sin(4.5*f+t+1.1*u) + 0.04*cos(5.0*f-3.0*u+t);
	float g = 0.5 + 0.5*sin(f*3.7-0.8+0.85*sin(u*4.7+v-t));
	float warm = smoothstep(-0.62, 0.66, 1.25*sin(0.8*u) + 0.46*sin(v*5.0+1.0+t));
	vec3 color = mix(violet*0.16, violet, smoothstep(0.0, 0.33, g));
	vec3 cool = mix(violet, cyan, smoothstep(0.41, 0.92, g));
	vec3 sunset = mix(pink, vec3(1.0, 0.82, 0.52)*pink.r + 0.12*pink, smoothstep(0.62, 0.96, g));
	color = mix(color, mix(cool, sunset, warm), smoothstep(0.28, 0.6, g));
	color = mix(color, vec3(1.0), 0.55*smoothstep(0.91, 1.0, g));
	color *= 0.74 + 0.2*sin(f*4.2-1.4) + 0.13*cos(3.0*u+4.0*v);
	vec3 bands = 0.5 + 0.5*cos(vec3(4.1,3.1,6.2)*f + 0.57*sin(4.0*u+v*2.0-t) + vec3(0.0,1.6,2.5));
	vec3 highlights = pow(clamp(bands, 0.0, 1.0), vec3(17.0,53.0,250.0));
	color += (0.34+0.19*sin(u*5.4)) * (highlights.x*vec3(0.84,0.93,1.0) + highlights.y*vec3(0.76,0.8,1.0) + highlights.z*vec3(1.0,0.92,0.98));
	return color;
}

float hash(vec2 p)
{
	vec3 q = fract(p.xyx * vec3(0.1031, 0.1030, 0.0973));
	q += dot(q, q.yzx + 33.33);
	return fract((q.x + q.y) * q.z);
}

// Vortices have a different phase and spin in each cell. Both displacement
// and its slope vanish before the cell boundary, even as the center drifts.
vec2 eddy(vec2 p, float t, float strength)
{
	float seed = hash(floor(p));
	float phase = seed * 6.283185;
	vec2 d = fract(p) - 0.5 - 0.06*vec2(cos(t+phase),sin(0.83*t-phase));
	float falloff = max(0.0, 1.0 - 5.3*dot(d,d));
	float angle = strength * (seed < 0.5 ? -1.0 : 1.0) * (1.0 + 0.23*sin(t+phase)) * sq(falloff)*falloff;
	float s = sin(angle);
	float c = cos(angle) - 1.0;
	return p + mat2(c,s,-s,c)*d;
}

vec3 fluid(vec2 pos, float t, float swirl, vec3 blue, vec3 teal, vec3 rose)
{
	// Backtrace through differently oriented flows, from fine curls to large rolls.
	vec2 p = pos;
	p.x += 0.09*swirl*sin(3.4*p.y+0.83*sin(2.1*p.x-t)+t);
	p.y += 0.08*swirl*cos(4.8*p.x+0.7*sin(3.5*p.y+t)-0.65*t);
	p = eddy(1.85*p + vec2(0.26,0.17), t, 1.15*swirl);
	p = eddy(mat2(0.56,0.42,-0.42,0.56)*p + vec2(0.67,0.48), -0.85*t, 3.5*swirl);
	p = eddy(mat2(0.64,-0.48,0.48,0.64)*p + vec2(0.22,0.42), 0.72*t, 5.4*swirl);

	// A continuous mixture of pigments covers the whole plane. Lighter
	// filaments follow the same flow and fade below the sampling resolution.
	float stream = 7.4*p.y + 3.2*p.x + 1.23*sin(4.7*p.x+0.8*cos(3.7*p.y+t)-t);
	stream += 0.42*sin(8.3*p.y-7.1*p.x+0.74*t) + 0.12*cos(17.0*p.x+3.2*p.y-t);
	float hue = stream + 0.58*sin(4.1*p.y+5.3*p.x+t);
	float width = fwidth(stream);
	vec3 dye = 0.5 + 0.5*cos(hue + vec3(0.0,2.094395,-2.094395));
	// The three weights, spaced 120 degrees apart, sum to 9/8 after squaring.
	dye = mix(dye*dye,vec3(0.375),smoothstep(0.8,3.0,width));
	vec3 pigment = (dye.x*blue + dye.y*teal + dye.z*rose) / 1.125;
	float fold = 0.5 + 0.5*sin(2.17*stream + sin(6.4*p.x-t)) * (1.0-smoothstep(0.4,1.5,width));
	float vein = 7.1*stream + 2.3*cos(6.2*p.y+0.4*t) + 0.63*sin(15.0*p.x+t);
	float silk = 0.5 + 0.5*cos(vein);
	float shine = mix(sq(sq(silk)),0.27,smoothstep(0.08,0.42,width));
	float threads = cos(16.3*stream+2.1*sin(vein*0.53)) * (1.0-smoothstep(0.03,0.18,width));
	vec3 color = mix(blue*0.42,pigment,0.59+0.41*fold) * (0.48 + 0.56*fold + 0.29*shine + 0.07*threads);
	color += (0.33*sq(sq(fold)) + 0.34*shine) * mix(pigment,vec3(1.0),0.73);
	return color;
}

vec3 aurora(vec2 pos, float t, float gain, float stars, vec3 violet, vec3 cyan, vec3 green)
{
	float haze = 0.5 + 0.5*sin(3.6*pos.y+1.4*cos(2.4*pos.x-0.26*t)+0.41*sin(5.6*pos.x+pos.y));
	vec3 sky = mix(vec3(0.012,0.024,0.085),vec3(0.065,0.15,0.31),haze);
	vec2 grid = pos*65.0;
	float seed = hash(floor(grid));
	vec2 star = fract(grid) - 0.22 - 0.56*vec2(fract(seed*71.0), fract(seed*109.0));
	sky += stars * smoothstep(0.68,1.0,seed) * exp(-dot(star,star)*155.0) * (0.72+0.28*sin(t*2.0+seed*45.0));

	// Vary the spacing of the curtains and filter out rays narrower than a texel.
	float ray = pos.x + 0.116*sin(2.05*pos.y+1.7*cos(1.43*pos.x+0.35*t));
	vec3 frequencies = vec3(168.0,436.0,938.0);
	vec3 contrast = vec3(0.21,0.13,0.08) * (1.0-smoothstep(1.5,3.15,frequencies*fwidth(ray)));
	float altitude = pos.y + 0.091*sin(2.51*ray-0.59*t+0.68*cos(1.9*pos.y));
	altitude = (altitude + 0.113*sin(3.37*pos.y+1.4*ray+0.28*t))/0.43;

	// Only three bands can contribute here. Their offsets are bounded by
	// 0.21, so their light fades out before they enter or leave this window.
	for(int i=0; i<3; ++i)
	{
		float band = floor(altitude)+float(i);
		float pattern = hash(vec2(band,7.13));
		float phase = pattern*6.283185;
		float u = ray*(2.8+3.55*fract(7.17*pattern)) + phase + 0.63*sin(1.75*ray+0.47*t+phase);
		float warp = 0.73*sin(1.35*u+phase+0.66*sin(t)) + 0.32*cos(2.3*u-t);
		float z = (float(i)-fract(altitude))*0.43 + 0.12*sin(u+warp) + 0.063*sin(2.1*u+phase) + 0.027*cos(4.6*u+warp);
		vec3 rays = frequencies*ray + vec3(2.3*sin(u*5.0+t),phase+t+1.570796,-t);
		float grain = 1.0 + dot(contrast,sin(rays));
		float intensity = gain * grain * (0.69+0.29*sin(1.47*u+phase)+0.12*cos(6.4*u+t));
		float curtain = smoothstep(-0.037,0.017,z)*exp(-max(0.0,z)*7.7)*(1.0-smoothstep(0.42,0.64,z));
		vec3 color = mix(cyan,green,0.5+0.5*cos(1.77*u+warp));
		color = mix(violet,color,smoothstep(-0.97,0.5,sin(0.63*u+phase)-2.5*z));
		sky += intensity * (curtain*color + 0.47*exp(-sq((z-0.006)/0.026))*mix(color,vec3(1.0),0.55));
	}
	return sky;
}

vec3 contours(vec2 p, float t, float frequency, float thickness, vec3 base, vec3 ink)
{
	vec2 h = p + vec2(0.085,-0.05);
	float phase = 0.76*t;
	vec2 q = h + vec2(0.105*sin(3.98*h.y+0.51*sin(3.13*h.x+0.7*phase)+0.6*phase),
		0.085*cos(5.25*h.x+0.83*sin(4.2*h.y-0.47*phase)-0.62*phase));
	float u = dot(q,vec2(5.07,2.55))+0.53*sin(3.63*q.y-0.85*phase)+0.43*phase;
	float v = dot(q,vec2(-2.75,6.95))+0.35*sin(4.5*q.x+0.4*phase)-0.35*phase;
	float hills = sin(u)+0.78*cos(v)+0.43*sin(0.68*u-1.03*v+0.78*phase+1.8)+0.21*cos(1.48*u+0.88*v-0.28*phase);
	float level = hills*1.29*frequency + 0.42 + 0.33*sin(0.52*t);
	// Measure width in height units so a flat summit becomes a pool of ink.
	float width = thickness*(0.105+0.029*cos(3.05*p.x+2.52*p.y+t)+0.04*sin(6.2*p.y-2.9*p.x-0.48*t));
	float pixel = max(fwidth(level)*0.57,0.0001);
	float line = abs(fract(level+0.5)-0.5);
	float mask = 1.0-smoothstep(width-pixel,width+pixel,line);
	return mix(base,ink,mix(mask,2.0*width,smoothstep(0.28,0.63,pixel)));
}

mat2 rotation(float angle)
{
	float c = cos(angle), s = sin(angle);
	return mat2(c,s,-s,c);
}

vec3 paperCut(vec2 p, float t, float shadows, vec3 bottom, vec3 middle, vec3 top)
{
	vec2 q = rotation(0.38)*p;
	q.x += 0.112*sin(5.87*q.y-0.6*t);
	q.y += 0.12*cos(5.14*q.x+0.44*t);
	float h = 3.72 + 1.78*cos(q.x*3.41+t*0.36) + 1.04*sin(q.y*4.65+t*0.62) +
		0.83*sin(q.x*5.82+q.y*2.86-0.63*t) + 0.38*cos(q.x*9.7-q.y*6.14+0.45*t);
	vec3 palette[8] = vec3[8](bottom, mix(bottom,middle,vec3(0.19,0.25,0.60)),
		mix(bottom,middle,vec3(0.56,0.66,1.0)), middle, mix(middle,top,vec3(0.71,0.16,0.0))*vec3(1.0,1.0,0.92),
		vec3(top.r,mix(middle.g,top.g,0.40),0.82*middle.b), top*vec3(1.0,0.77,0.64), top);
	float edge = fwidth(h)*0.65+0.0001;
	// dFdy points in opposite directions on the GL screen and its FBOs.
	vec2 gradient = vec2(dFdx(h),-dFdy(h)*sign(dFdy(vUv.y)));
	float sun = dot(gradient,vec2(0.64,0.77))/max(length(gradient),0.000001);
	vec3 color = bottom;
	for(int i=1; i<=7; ++i)
	{
		float d = h-float(i);
		float shadow = exp(-max(-d,0.0)*mix(12.0,3.2,sun*0.5+0.5));
		color *= 1.0-shadows*shadow*(0.39+0.22*sun);
		float rim = 0.16*exp(-sq(d/0.027))*(0.7+0.3*sun);
		color = mix(color,palette[i]+rim,smoothstep(-edge,edge,d));
	}
	return color;
}

vec3 silk(vec2 p, float t, float glow, float size, vec3 a, vec3 b, vec3 c)
{
	vec3 color = vec3(0.014,0.021,0.079)+0.074*vec3(0.69,0.46,1.0)*(0.6+0.46*cos(4.0*p.y+1.67*p.x));
	for(int i=0; i<3; ++i)
	{
		float j = float(i);
		vec2 v = rotation(0.24-0.18*j)*p;
		// Vary the bends of distant ribbons without shearing the central weave.
		float drift = 0.78*v.y*smoothstep(0.5,2.5,abs(v.y));
		float phase = 2.38*v.x+0.57*t+2.02*j+drift;
		float center = v.y+0.166*sin(phase)+0.124*sin(4.7*v.x-j-0.39*t-1.37*drift)+0.072*(j-1.0);
		float d = fract(center+0.5)-0.5;
		float width = size*(0.016+0.129*sq(0.5+0.5*cos(4.24*v.x-0.45*t+j*1.7+drift)));
		float f = d/width;
		float line = 78.0*f+0.85*sin(2.0*f+4.0*phase);
		float ridges = 0.5+0.5*cos(line);
		// Filter unresolved strands to their mean. The narrower sections also
		// lose contrast as the strands converge, independent of cache resolution.
		vec2 gradient = abs(vec2(dFdx(line),dFdy(line)));
		float pixel = max(abs(dFdy(p.y)),0.000001);
		ridges = mix(ridges*sq(ridges),0.3125,smoothstep(1.45,3.14,max(gradient.x,gradient.y)));
		ridges *= 1.0-smoothstep(0.4,3.1,(gradient.x+gradient.y)/(1080.0*pixel));
		float threads = (0.16+0.84*ridges)*exp(-sq(f*1.12));
		float hem = abs(d)-width;
		float filterWidth = sqrt(sq(1.0/270.0)+0.25*sq(fwidth(hem)));
		float edge = exp(-sq(hem/filterWidth))/(270.0*filterWidth);
		float halo = 0.23*exp(-sq(hem*40.0))+0.08*exp(-sq(d/0.16));
		float energy = (0.55+1.2*sq(0.5+0.5*sin(3.3*v.x+0.45*t+j)))*(1.0-smoothstep(0.40,0.495,abs(d)));
		vec3 hue = i == 0 ? a : (i == 1 ? b : c);
		color += energy*hue*(threads+0.69*edge+glow*halo);
	}
	return 1.0-exp(-color*1.29);
}

float valueNoise(vec2 p)
{
	vec2 b = floor(p), f = fract(p);
	f = f*f*(3.0-2.0*f);
	return mix(mix(hash(b),hash(b+vec2(1.0,0.0)),f.x),mix(hash(b+vec2(0.0,1.0)),hash(b+1.0),f.x),f.y);
}

float cloudNoise(vec2 p)
{
	float sum = 0.0, amplitude = 0.52;
	for(int i=0; i<5; ++i)
	{
		sum += amplitude*valueNoise(p);
		p = mat2(1.69,1.17,-1.17,1.69)*p+vec2(6.3,-12.8);
		amplitude *= 0.5;
	}
	return sum;
}

vec3 starsAt(vec2 grid, float t, float pixel)
{
	vec2 id = floor(grid);
	float seed = hash(id);
	vec2 shift = id+vec2(8.412,73.1);
	vec2 d = fract(grid)-0.18-0.64*vec2(hash(shift),hash(shift+vec2(18.6,5.7)));
	float hot = smoothstep(0.78,1.0,seed)*(0.72+0.28*cos(t*1.41+seed*393.0));
	float r2 = dot(d,d);
	float rays = exp(-204.0*abs(d.x*d.y)-46.0*r2)*smoothstep(0.986,1.0,seed);
	float spread = 1.0+70.0*pixel*pixel;
	float glow = exp(-420.0*r2/spread)/spread+0.17*exp(-26.0*r2);
	vec3 tint = mix(vec3(0.44,0.7,1.0),vec3(1.0,0.77,0.61),hash(id+13.6));
	return tint*hot*(glow+1.95*rays)*(1.0-smoothstep(0.14,0.55,pixel));
}

vec3 nebula(vec2 p, float t, float density, float stars, vec3 blue, vec3 rose, vec3 core)
{
	float pixel = fwidth(p.y);
	p = rotation(-0.53)*p;
	vec2 q = p*2.65+vec2(2.3,0.72);
	float w = cloudNoise(q+vec2(0.09,-0.056)*t);
	float gas = cloudNoise(q*1.41+1.73*w+vec2(-0.065,0.052)*t);
	float dust = cloudNoise(q*3.75+gas*vec2(0.66,1.46)-t*0.068);
	float band = 0.57+0.43*cos(4.46*p.y+1.66*sin(p.x*2.42)+4.0*w-0.39);
	float f = 0.88*gas+0.51*dust+0.56*band+0.26*(density-1.0);
	vec3 mist = mix(blue,rose,smoothstep(0.28,0.65,w))*sq(smoothstep(0.62,1.61,f));
	mist += vec3(0.81,0.43,0.91)*sq(sq(smoothstep(0.94,1.57,f)));
	mist += core*1.47*sq(sq(smoothstep(1.19,1.7,f)));
	vec3 color = (vec3(0.012,0.017,0.066)+density*mist)*(0.34+0.66*smoothstep(0.22,0.62,dust));
	return color+stars*(starsAt(p*34.0,t,34.0*pixel)+starsAt((p+1.58)*75.0,0.64*t,75.0*pixel)*0.66);
}

float peakHeight(float x, int layer, float t)
{
	float j = float(layer);
	float u = x+peakSpeed(layer)*0.041*t+71.0*j;
	float noiseX = u*5.31;
	float ridge = 0.0, amplitude = 0.57;
	for(int i=0; i<6; ++i)
	{
		vec2 key = vec2(floor(noiseX),4.71);
		ridge += amplitude*mix(hash(key),hash(key+vec2(1.0,0.0)),fract(noiseX));
		amplitude *= 0.5;
		noiseX = noiseX*2.17+1.648;
	}
	return 0.059+0.085*j-uParams[1].y*(0.237*abs(sin(1.83*u+0.74*j))+0.206*(ridge-0.48));
}

vec3 sunsetSky(vec2 sky, float t, float pixel)
{
	vec3 color = mix(uParams[2].rgb,uParams[3].rgb,smoothstep(-0.58,0.19,sky.y));
	color = mix(color,uParams[4].rgb,smoothstep(-0.24,0.06,sky.y));
	vec2 sun = sky-vec2(0.195,-0.091);
	float size = uParams[1].z;
	float radius = length(sun);
	color += vec3(0.61,0.27,0.078)*exp(-radius*5.18)*min(size,1.0);
	float disk = 1.0-smoothstep(-pixel,pixel,radius-0.119*size);
	vec3 light = mix(vec3(1.0,1.0,0.8),vec3(1.0,0.75,0.36),clamp(0.5+sun.y*4.0,0.0,1.0));
	color = mix(color,light,disk*min(100.0*size,1.0));
	color += starsAt(sky*42.0,t,pixel*42.0)*0.62*(1.0-smoothstep(-0.42,-0.16,sky.y));
	float cloud = valueNoise(sky*vec2(3.0,45.0)-vec2(0.14*t,0.0))+0.62*valueNoise(sky*vec2(8.0,134.0)-vec2(0.32*t,0.0));
	return color+vec3(0.42,0.25,0.14)*smoothstep(0.92,1.52,cloud)*exp(-sq((sky.y+0.23)/0.17));
}

vec3 peaks(vec2 center, float span, vec2 scale, float t)
{
	vec2 eye = (vUv-0.5)*span*scale;
	float height = uParams[1].w;
	if(height > 0.0)
	{
		// Top five rows store signed heights in two UNORM channels. A linear
		// texture lookup can interpolate them before decoding on the next pass.
		float width = round(1.0/dFdx(vUv.x));
		float row = vUv.y*height;
		if(row < float(PEAK_LAYERS))
		{
			int i = int(row);
			float h = peakHeight(eye.x+center.x*scale.x*peakSpeed(i),i,t)/1.3+0.5;
			float lo = fract(h*255.0);
			return vec3(h-lo/255.0,lo,0.0);
		}
		float skyHeight = height-float(PEAK_LAYERS);
		eye.y = ((row-float(PEAK_LAYERS))/skyHeight-0.5)*span*scale.y;
		vec2 origin = cachedSkyOrigin(center,vec2(width,skyHeight),span);
		return sunsetSky(eye+origin*scale,t,span*scale.y/skyHeight);
	}
	float pixel = max(fwidth(eye.y),0.000001);
	vec2 sky = eye+skyOrigin(center)*scale;
	vec3 color = sunsetSky(sky,t,pixel);
	float sunLight = peakLighting(sky.x,uParams[1].z);
	for(int i=0; i<PEAK_LAYERS; ++i)
	{
		float speed = peakSpeed(i);
		float top = peakHeight(eye.x+center.x*scale.x*speed,i,t);
		color = mountain(color,i,eye.y+center.y*speed-top,pixel,sunLight);
	}
	return color;
}

// Shade a single unwrapped strip for all tees. The vertex stream bends it
// along each individual world-space history, even on frames reusing it.
vec3 trailSilk(float u, float d, float t, float px)
{
	vec3 c = vec3(0.0);
	float scale = smoothstep(-0.01,0.22,u)*(1.0-0.48*u);
	for(int i=0; i<3; ++i)
	{
		float k = float(i);
		float a = u*(10.0+0.8*k)+k*2.22+(i == 1 ? -t : t);
		float offset = d-scale*(26.0*sin(a)+7.0*sin(1.6*k+23.0*u+t));
		float spread = (5.0+12.0*abs(cos(a+0.65)))*scale+1.1;
		float n = offset/spread;
		vec3 col = i == 0 ? mix(vec3(0.1,0.84,1.0),vec3(0.48,0.18,1.0),u) :
			i == 1 ? mix(vec3(1.0,0.44,0.18),vec3(1.0,0.12,0.52),smoothstep(0.0,0.44,u)) :
			mix(vec3(0.71,0.2,1.0),vec3(0.09,0.47,1.0),u);
		float strands = 1.0-smoothstep(0.10,0.32,abs(fract(2.7*n)-0.5));
		float fine = mix(0.38,strands,smoothstep(3.0,10.0,spread/px));
		c += col*(0.24*exp2(-sq(offset/(spread+8.0)))+0.84*exp2(-sq(n))*fine);
		c += mix(col,vec3(1.0),0.24)*(1.0-smoothstep(0.95-0.55*px,0.95+0.55*px,abs(offset)))*0.94;
	}
	return c;
}

vec3 trailStarfall(float u, float d, float t)
{
	vec2 p = vec2(u*12.0,d*0.054);
	vec2 drift = vec2(cos(t),sin(t));
	float n = cloudNoise(p+drift);
	float a = cloudNoise(p*1.33+n*3.0-drift*1.1);
	float b = cloudNoise(p*1.75+vec2(17.0,2.0*a)+drift.yx);
	float x = (a-0.46)*2.3+0.75*(n-0.5)+0.19;
	vec3 c = mix(vec3(0.14,0.22,1.0),vec3(0.95,0.13,0.85),smoothstep(0.30,0.75,b));
	float r = (d+7.0*sin(u*18.0+t))/(30.0-14.0*u);
	c *= 0.13*exp2(-sq(r*0.57))+(0.55+1.45*x)*exp2(-sq(r));
	c += vec3(0.84,0.39,0.92)*sq(clamp(x,0.0,1.0))*exp2(-sq(r*0.8));
	return c+vec3(0.34,0.41,1.0)*exp2(-sq((r+(b-0.55)*1.7)*4.6))*(1.0-u);
}

void main()
{
	vec4 args = uParams[0];
	if(args.x > 7.5)
	{
		float u = vUv.x;
		float d = (vUv.y-0.5)*152.0;
		vec3 rgb = args.x < 8.5 ? trailSilk(u,d,args.y,args.z) : trailStarfall(u,d,args.y);
		float fade = smoothstep(0.0,0.28,1.0-u)*smoothstep(0.0,14.0,76.0-abs(d));
		fade *= 1.0-smoothstep(13.0+u*620.0,19.0+u*1150.0,abs(d));
		rgb = clamp(rgb,0.0,1.0);
		float alpha = max(rgb.r,max(rgb.g,rgb.b));
		outColor = vec4(rgb/max(alpha,0.0001),alpha*fade);
		return;
	}
	vec2 center = vec2(uParams[2].w, uParams[3].w);
	vec2 pos = (center + (vUv - 0.5)*uParams[4].w)*args.zw;
	vec3 a = uParams[2].rgb;
	vec3 b = uParams[3].rgb;
	vec3 c = uParams[4].rgb;
	vec3 color;
	if(args.x < 0.5)
		color = liquid(pos, args.y, uParams[1].y, a, b, c);
	else if(args.x < 1.5)
		color = fluid(pos, args.y, uParams[1].y, a, b, c);
	else if(args.x < 2.5)
		color = aurora(pos, args.y, uParams[1].y, uParams[1].z, a, b, c);
	else if(args.x < 3.5)
		color = contours(pos, args.y, uParams[1].y, uParams[1].z, a, b);
	else if(args.x < 4.5)
		color = paperCut(pos, args.y, uParams[1].y, a, b, c);
	else if(args.x < 5.5)
		color = silk(pos, args.y, uParams[1].y, uParams[1].z, a, b, c);
	else if(args.x < 6.5)
		color = nebula(pos, args.y, uParams[1].y, uParams[1].z, a, b, c);
	else
	{
		color = peaks(center,uParams[4].w,args.zw,args.y);
		if(uParams[1].w > 0.0)
		{
			// Brightness applies after decoding and composing the layers.
			outColor = vec4(color,1.0);
			return;
		}
	}
	outColor = vec4(color*uParams[1].x, 1.0);
}
#else
#ifdef TW_VULKAN
layout(set = 0, binding = 0) uniform sampler2D uSource;
layout(set = 1, binding = 0) uniform sampler2D uAux;
#else
uniform sampler2D uSource;
uniform sampler2D uAux;
#endif

vec3 composePeaks(vec4 args)
{
	vec2 center = vec2(uParams[2].w,uParams[3].w);
	vec2 cached = uParams[1].zw;
	float span = uParams[4].w;
	vec2 crop = (vUv-0.5)*args.y;
	vec2 eye = crop*span*args.zw;
	vec2 size = vec2(textureSize(uSource,0));
	float rows = float(PEAK_LAYERS);
	vec2 skySize = vec2(size.x,size.y-rows);
	vec2 origin = skyOrigin(center);
	vec2 uv = 0.5+crop+(origin-cachedSkyOrigin(cached,skySize,span))/span;
	// Never filter the first row of sky with the last height strip.
	uv.y = (rows+max(0.5,uv.y*skySize.y))/size.y;
	vec3 color = textureLod(uSource,uv,0.0).rgb;
	float sunLight = peakLighting(eye.x+origin.x*args.z,uParams[1].y);
	float pixel = max(fwidth(eye.y),0.000001);
	float offset = (center.x-cached.x)/span;
	for(int i=0; i<PEAK_LAYERS; ++i)
	{
		float speed = peakSpeed(i);
		vec2 coord = vec2(0.5+crop.x+offset*speed,(float(i)+0.5)/size.y);
		vec2 packedHeight = textureLod(uSource,coord,0.0).rg;
		float top = (packedHeight.r+packedHeight.g/255.0-0.5)*1.3;
		color = mountain(color,i,eye.y+center.y*speed-top,pixel,sunLight);
	}
	return color*uParams[1].x;
}

vec4 highlights(vec2 uv, float threshold)
{
	vec3 c = textureLod(uSource, uv, 0.0).rgb;
	float peak = max(max(c.r,c.g),c.b);
	float key = smoothstep(min(threshold,0.999),1.0,peak) * smoothstep(1.01,1.55,c.r+c.g+c.b);
	return vec4(c*c*key*key,key);
}

vec4 gaussian(vec2 sigma)
{
	// Wider kernels need contiguous samples. Read pairs of adjacent texels
	// with linear filtering, also when downsampling between texel centers.
	vec2 size = vec2(textureSize(uSource, 0));
	float radius = dot(sigma, size);
	if(radius > 4.0)
	{
		vec2 axis = sigma / radius;
		float phase = fract(dot(vUv * size, sign(axis)));
		float falloff = -0.72134752 / (radius * radius);
		int halfWidth = int(ceil(1.25 * radius));
		vec4 total = vec4(0.0);
		float weights = 0.0;
		for(int i = -halfWidth; i <= halfWidth; ++i)
		{
			float offset = 2.0 * float(i) - phase;
			float weight = exp2(falloff * offset * offset);
			total += textureLod(uSource, vUv + axis * offset, 0.0) * weight;
			weights += weight;
		}
		return total / weights;
	}
	// Symmetric, normalized Gaussian taps in units of sigma.
	vec4 sum = textureLod(uSource, vUv, 0.0) * 0.204164;
	sum += (textureLod(uSource, vUv + sigma*0.5, 0.0) + textureLod(uSource, vUv - sigma*0.5, 0.0)) * 0.180174;
	sum += (textureLod(uSource, vUv + sigma, 0.0) + textureLod(uSource, vUv - sigma, 0.0)) * 0.123832;
	sum += (textureLod(uSource, vUv + sigma*1.5, 0.0) + textureLod(uSource, vUv - sigma*1.5, 0.0)) * 0.066282;
	sum += (textureLod(uSource, vUv + sigma*2.0, 0.0) + textureLod(uSource, vUv - sigma*2.0, 0.0)) * 0.027630;
	return sum;
}

vec3 bloom(vec2 uv)
{
	vec4 glow = textureLod(uAux, uv, 0.0);
	// Local coverage suppresses flat bright sky while retaining point lights.
	return glow.rgb / (1.0 + 9.0*glow.a*glow.a*glow.a);
}

vec3 motion(vec4 args, vec4 movement)
{
	vec2 d = (vUv-movement.zw)*vec2(args.z,1.0);
	float focus = args.w > 0.0 ? smoothstep(0.07*args.w,0.35*args.w,length(d)) : 1.0;
	vec2 offset = movement.xy * focus;
	int count = int(args.y);
	// Stratify long trails to avoid repeating a high-contrast edge at every
	// sample. Keep the pattern fixed in screen space to prevent flickering.
	float gap = length(offset * vec2(textureSize(uSource, 0))) / float(count);
	float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
	float jitter = (noise - 0.5) * smoothstep(1.0, 3.0, gap);
	vec3 sum = vec3(0.0);
	for(int i=0; i<count; ++i)
	{
		float t = (float(i) + 0.5 + jitter) / float(count) - 0.5;
		sum += textureLod(uSource, vUv + offset*t, 0.0).rgb;
	}
	return sum / float(count);
}

void main()
{
	vec4 args = uParams[0];
	vec2 stepUv = uParams[1].xy;
	int mode = int(args.x);
	if(mode == 0)
		outColor = vec4(textureLod(uSource, stepUv + vUv*args.y, 0.0).rgb, 1.0);
	else if(mode == 1)
	{
		vec2 other = vec2(stepUv.x,-stepUv.y);
		outColor = 0.25 * (highlights(vUv+stepUv, args.y) + highlights(vUv-stepUv, args.y) + highlights(vUv+other, args.y) + highlights(vUv-other, args.y));
	}
	else if(mode == 2)
		outColor = gaussian(stepUv);
	else if(mode == 3)
	{
		vec3 original = textureLod(uSource, vUv, 0.0).rgb;
		vec2 d = stepUv*1.65;
		vec2 other = vec2(d.x,-d.y);
		vec3 halo = bloom(vUv)*1.9 + (bloom(vUv+d)+bloom(vUv-d)+bloom(vUv+other)+bloom(vUv-other))*0.36;
		vec3 light = halo * uParams[2].rgb * args.y;
		outColor = vec4(original + (1.0-original)*(1.0-exp(-light)),1.0);
	}
	else if(mode == 4)
		outColor = vec4(motion(args, uParams[1]), 1.0);
	else if(mode == 6)
		outColor = vec4(composePeaks(args), 1.0);
	else
	{
		vec3 blurred = textureLod(uAux, vUv, 0.0).rgb;
		if(args.y < 1.0)
			blurred = mix(textureLod(uSource, vUv, 0.0).rgb, blurred, args.y);
		outColor = vec4(blurred, 1.0);
	}
}
#endif
