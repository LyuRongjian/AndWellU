plugins {
    alias(libs.plugins.android.library)
}

android {
    namespace = "com.ezlang.api"
    compileSdk = 36

    defaultConfig {
        minSdk = 28
        consumerProguardFiles("consumer-rules.pro")
    }

    // AIDL 是本模块存在的理由：Stub/Proxy 必须由构建生成，手写等于把契约变成手写代码。
    buildFeatures { aidl = true }
}

// 这里不写 org.jetbrains.kotlin.android：AGP 9 已内置 Kotlin 支持，
// 再挂旧插件会直接失败（AndWellU 用的是 AGP 9，跟 EzLang 仓库那边不同代）。
// 与 app 模块保持一致的依赖形态——契约模块不需要任何第三方库。
dependencies {
    implementation(libs.androidx.core.ktx)
}
