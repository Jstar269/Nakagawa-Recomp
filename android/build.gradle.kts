// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

buildscript {
    repositories {
        mavenCentral()
    }
    dependencies {
        // Select the Kotlin version used by AGP's built-in Kotlin support.
        classpath("org.jetbrains.kotlin:kotlin-gradle-plugin:2.5.0")

        // These constraints apply to AGP's tool classpath (#3683).
        constraints {
            add("classpath", "com.google.guava:guava:33.8.0-jre")
            add("classpath", "org.apache.commons:commons-lang3:3.22.0")
            add("classpath", "org.apache.httpcomponents:httpclient:4.5.14")
            add("classpath", "org.bitbucket.b_c:jose4j:0.9.7")
            add("classpath", "org.bouncycastle:bcpkix-jdk18on:1.87")
            add("classpath", "org.bouncycastle:bcprov-jdk18on:1.87")
            add("classpath", "org.bouncycastle:bcutil-jdk18on:1.87")
            add("classpath", "org.jdom:jdom2:2.0.6.1")
        }
    }
}

plugins {
    id("com.android.application") version "9.5.3" apply false
}
