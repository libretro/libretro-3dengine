#version 450
/* enum render_mode: 0 = model viewer, 1 = model viewer + discard hack,
 * 2 = scene walker, 3 = image viewer. */
layout(constant_id = 0) const int MODE = 0;

layout(location = 0) in vec2 vTex;
layout(location = 1) in vec4 vNormal;
layout(location = 2) in vec4 vPos;

/* struct render_lighting */
layout(set = 0, binding = 0) uniform Lighting
{
   vec4 lightPos;
   vec4 lightAmbient;
   vec4 eyePos;
} u;

layout(set = 1, binding = 0) uniform sampler2D sDiffuse;
layout(set = 1, binding = 1) uniform sampler2D sAmbient;

/* struct render_material */
layout(set = 1, binding = 2) uniform Material
{
   vec4 ambient; /* a = 1: just this color, there is no texture */
   vec4 diffuse; /* likewise */
   vec4 specular;
   vec4 params; /* x = specular power, y = alpha mod */
} m;

layout(location = 0) out vec4 outColor;

void main()
{
   vec4 colorDiffuseFull = texture(sDiffuse, vTex);
   vec4 colorAmbientFull = texture(sAmbient, vTex);

   /* Lit from a point, or where the material's ambient color is white
    * not at all. */
   if (MODE == 3)
   {
      vec3 toLight = u.lightPos.xyz - vPos.xyz;
      float lit    = 100.0 * inversesqrt(dot(toLight, toLight))
         * smoothstep(0.0, 1.0, dot(normalize(toLight), vNormal.xyz));
      outColor     = vec4(colorDiffuseFull.rgb * mix(u.lightAmbient.rgb + lit,
               vec3(1.0), m.ambient.rgb), m.params.y);
      return;
   }

   if (MODE == 1 && colorDiffuseFull.a < 0.5)
      discard;

   vec3 lightDir = (MODE == 2) ? normalize(vPos.xyz - u.lightPos.xyz) : u.lightPos.xyz;

   vec3 colorDiffuse = mix(m.diffuse.rgb, colorDiffuseFull.rgb,
         vec3(colorDiffuseFull.a * (1.0 - m.diffuse.a)));
   vec3 colorAmbient = mix(m.ambient.rgb, colorAmbientFull.rgb,
         vec3(colorAmbientFull.a * (1.0 - m.ambient.a)));

   vec3 normal       = normalize(vNormal.xyz);
   float directivity = dot(lightDir, -normal);

   vec3 diffuse = colorDiffuse * clamp(directivity, 0.0, 1.0);
   vec3 ambient = colorAmbient * u.lightAmbient.rgb;

   vec3 modelToFace = (MODE == 2) ? normalize(u.eyePos.xyz - vPos.xyz) : normalize(-vPos.xyz);
   float specularity = pow(clamp(dot(modelToFace, reflect(lightDir, normal)), 0.0, 1.0), m.params.x);
   vec3 specular = m.specular.rgb * specularity;

   float alpha = (MODE == 1) ? m.params.y : m.params.y * colorDiffuseFull.a;
   outColor = vec4(diffuse + ambient + specular, alpha);
}
