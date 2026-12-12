#!/usr/bin/env bash
# Both workflows run the required selfhost tests against a new compiler.
set -euo pipefail

sudo apt-get update
sudo apt-get install --no-install-recommends -y \
  build-essential ca-certificates cmake ninja-build pkg-config python3.12 curl jq xz-utils \
  libtomlplusplus-dev libjson-c-dev libgmp-dev libxml2-dev \
  zlib1g-dev libzstd-dev libedit-dev libncurses-dev
python3.12 -B tools/validate_package.py

lock=contracts/toolchain.lock.json
version=$(jq -er .llvm_version "$lock")
url=$(jq -er .artifact_sources.llvm "$lock")
sha=$(jq -er .artifact_hashes.llvm_archive_sha256 "$lock")
llvm="$RUNNER_TEMP/llvm"
curl -fLsS --retry 3 "$url" -o "$RUNNER_TEMP/llvm.tar.xz"
printf '%s  %s\n' "$sha" "$RUNNER_TEMP/llvm.tar.xz" | sha256sum -c -
python3.12 -B tools/extract_release_llvm.py "$RUNNER_TEMP/llvm.tar.xz" "$llvm" "$version"
rm "$RUNNER_TEMP/llvm.tar.xz"

seed="$RUNNER_TEMP/seed"
compiler="$RUNNER_TEMP/compiler"
common=(-G Ninja -DCMAKE_BUILD_TYPE=Release "-DCMAKE_CXX_COMPILER=$llvm/bin/clang++")
resources() {
  ln -s "$GITHUB_WORKSPACE/stdlib" "$1/stdlib"
  ln -s "$seed/runtime" "$1/runtime"
  ln -s "$llvm/bin" "$1/toolchain"
}

ulimit -S -s 32768
status=0
stage0=$(python3.12 -B tools/fetch_stage0.py --target linux-x86_64 --out-dir "$RUNNER_TEMP/stage0") || status=$?
case "$status" in
  0)
    cmake -S . -B "$seed" "${common[@]}" -DLANG_BUILD_CPP_COMPILER=OFF
    cmake --build "$seed" --parallel 2 --target lang_native_runtime lang_hosted_runtime
    # The release contains older resources. Compile the current checkout with its own runtime.
    mkdir "$RUNNER_TEMP/bootstrap"
    cp "$stage0" "$RUNNER_TEMP/bootstrap/woozyc"
    resources "$RUNNER_TEMP/bootstrap"
    "$RUNNER_TEMP/bootstrap/woozyc" build --project selfhost/lang.toml --source-make --jobs 2 \
      --opt 0 --out-dir "$compiler"
    ;;
  2)
    echo "Unpinned Stage-0. Building the frozen C++ seed once."
    # The C++ helper launches Ninja separately from cmake --build.
    printf '%s\n' '#!/bin/sh' 'exec /usr/bin/ninja -j2 "$@"' > "$RUNNER_TEMP/stage0-ninja"
    chmod +x "$RUNNER_TEMP/stage0-ninja"
    cmake -S . -B "$seed" "${common[@]}" -DLANG_ENABLE_LLVM=ON "-DLLVM_DIR=$llvm/lib/cmake/llvm" \
      "-DLANG_NATIVE_NINJA=$RUNNER_TEMP/stage0-ninja" \
      "-DCMAKE_C_COMPILER=$llvm/bin/clang" "-Dzstd_STATIC_LIBRARY=/usr/lib/$(gcc -print-multiarch)/libzstd.a"
    cmake --build "$seed" --parallel 2 --target woozyc lang_stdlib_fs_at_runtime_test lang_stdlib_fs_copy_runtime_test
    # These suites are currently registered only in the C++ build.
    ctest --test-dir "$seed" --output-on-failure --no-tests=error -R '^stdlib\.fs_(at|copy|remove)\.'
    "$seed/woozyc" build --project selfhost/lang.toml --package-objects --opt 0 --out-dir "$compiler"
    ;;
  *)
    printf 'Stage-0 verification failed: %s\n' "$stage0" >&2
    exit "$status"
    ;;
esac

resources "$compiler"
test_build="$RUNNER_TEMP/selfhost-test"
cmake -S . -B "$test_build" "${common[@]}" -DBUILD_TESTING=ON \
  -DLANG_BUILD_CPP_COMPILER=OFF "-DLANG_WOOZY_COMPILER=$compiler/program"
python3.12 -B tools/verify_release_tests.py --test-dir "$test_build" --compiler "$compiler/program"
