// qembian hosted (android-hosted/README.md): the 808 on the hosted-arm64 kernel and translator, no QEMU (project android-app)
pluginManagement {
    repositories { google(); mavenCentral(); gradlePluginPortal() }
}
dependencyResolutionManagement {
    repositoriesMode.set(RepositoriesMode.FAIL_ON_PROJECT_REPOS)
    repositories { google(); mavenCentral() }
}
rootProject.name = "qembian-hosted"
include(":app")
