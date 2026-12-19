import re
with open('android/app/build.gradle.kts', 'r') as f:
    content = f.read()

content = content.replace(
    'signingConfig = signingConfigs.getByName("debug")',
    'signingConfig = signingConfigs.getByName("debug")\n            proguardFiles(getDefaultProguardFile("proguard-android-optimize.txt"), "proguard-rules.pro")'
)

with open('android/app/build.gradle.kts', 'w') as f:
    f.write(content)
