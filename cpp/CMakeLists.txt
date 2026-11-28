cmake_minimum_required(VERSION 3.22)
project(GlimmithCoopMods)

# RE-UE4SS is pinned to tag v4.0.0 (commit 30afe5ff), the same build installed in the game.
add_subdirectory(RE-UE4SS)
add_subdirectory(GlimmithCoopNative)
