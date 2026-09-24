import org.jetbrains.kotlin.gradle.tasks.KotlinCompile

plugins {
    id("com.android.library")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "com.remixer_dec.texture.core"
    compileSdk = 35

    defaultConfig {
        minSdk = 24
        ndk {
            abiFilters += "armeabi-v7a"
        }
    }

    buildFeatures {
        buildConfig = false
        resValues = false
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions { jvmTarget = "17" }

    sourceSets["main"].java.srcDirs("src/main/kotlin")
    sourceSets["main"].jniLibs.srcDirs("src/main/jniLibs")
}

tasks.register<JavaExec>("contractCheck") {
    group = "verification"
    description = "Runs dependency-free DDS and similarity contract checks."
    val testCompile = tasks.named<KotlinCompile>("compileDebugUnitTestKotlin")
    dependsOn(testCompile)
    classpath(
        layout.buildDirectory.dir("tmp/kotlin-classes/debug"),
        layout.buildDirectory.dir("tmp/kotlin-classes/debugUnitTest"),
        testCompile.map { it.libraries },
    )
    mainClass.set("com.remixer_dec.texture.core.TextureCoreContractCheckKt")
}
