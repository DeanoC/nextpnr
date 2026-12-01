#!/bin/bash

export MISTRAL_PATH=${DEPS_PATH}/mistral

function get_dependencies {
    # Fetch mistral
    mkdir -p ${MISTRAL_PATH}
    git clone --recursive https://github.com/DeanoC/mistral.git ${MISTRAL_PATH}
    pushd ${MISTRAL_PATH}
    git reset --hard ${MISTRAL_REVISION}
    popd
}

function build_nextpnr {
    export PATH=${GITHUB_WORKSPACE}/.yosys/bin:$PATH
    mkdir build
    pushd build
    cmake .. -DARCH=mistral -DMISTRAL_ROOT=${MISTRAL_PATH} -DBUILD_TESTS=ON -DMISTRAL_REQUIRE_GPIO_SOURCE_WAVE=ON
    make nextpnr-mistral nextpnr-mistral-test nextpnr-mistral-ff-core-config nextpnr-mistral-gpio-core-config nextpnr-mistral-lut-carry-decode nextpnr-command-settings-test nextpnr-heap-control-set-test nextpnr-reserved-route-slack-test nextpnr-gpu-lease-test -j`nproc`
    popd
}

function run_tests {
    export PATH=${GITHUB_WORKSPACE}/.yosys/bin:$PATH
    python3 common/route/tests/router2_profile.py
    ctest --test-dir build -R '^nextpnr-(command-settings|heap-control-set|reserved-route-slack|gpu-lease)-test$' --output-on-failure
    ctest --test-dir build -R '^nextpnr-mistral-(command-settings|gpu-lease|clock-edge-ranges|routed-delay-ranges)-cli$|^nextpnr-mistral-(ff|gpio)-core-(reference|native-reference|native-parser|reference-cli|parser)$|^nextpnr-mistral-lut-(core-(reference|cli)|carry-(reference|parser))$|^nextpnr-mistral-lut-route-min-(reference|cli)$' --output-on-failure
    ctest --test-dir build -R '^nextpnr-mistral-routed-placement-(controller|refiner|cli|route)$' --output-on-failure
    ./build/nextpnr-mistral-test --gtest_filter='LabPinmapTest.RoutedBufferCacheRefreshPreservesGraphAndRestoresNativeLegality:LutBranchBudget.ExpiryAfterBestCandidateRestoresOriginalState:RoutedPlacement.PostRouteLutReceiptRejectsUndeclaredCellsClocksAndRegisters:RoutedPlacement.StalePlanCannotMoveTheFreshPlacement:RoutedPlacementRoutes.*'
    ./build/nextpnr-mistral-test --gtest_filter='HpsInterrupts.*:HpsClocksResets.*:HpsLwBridge.*:HpsBridgePortSize.*:HpsFabricBels.*:HpsTieOffs.*:FfCoreTimingTest.*:LutInputDelayTest.FfSynchronousClearReference*:GpioCoreTimingTest.*:LutCoreTimingTest.*:CriticalCohort.MeasuredModelBindsLutReferenceModeAndData'
    ./build/nextpnr-mistral-test --gtest_filter='LutRouteMinimum.*:LutRouteMinimumTest.*:CriticalCohort.MeasuredModelBindsLutRouteMinimumModeAndData'
    ./build/nextpnr-mistral-test --gtest_filter='IoDelayTest.NativeClockForwarding*:IoDelayTest.RoutedRangesDoNotDependOnExternalIoConstraints:IoDelayTest.RoutedRangesAffectSkewAwareClockRoutes:IoDelayTest.ClockEdgeRanges*:CriticalCohort.MeasuredModelPreservesRoutedRangesAndRejectsDifferentRangeMode'
    python3 mistral/tests/router2_profile.py --nextpnr build/nextpnr-mistral --output build/router2-profile
    python3 mistral/tests/router2_undriven.py --nextpnr build/nextpnr-mistral --output build/router2-undriven
    python3 mistral/tests/pad_clock.py
    python3 mistral/tests/pad_clock_route.py \
        --yosys "$(command -v yosys)" \
        --nextpnr build/nextpnr-mistral \
        --output build/pad-clock-route
    python3 mistral/tests/fes_cart_const_outputs.py \
        --yosys "$(command -v yosys)" \
        --nextpnr build/nextpnr-mistral \
        --output build/fes-cart-const-outputs
}

function run_archcheck {
    pushd build
    ./nextpnr-mistral --device 5CEBA2F17A7 --test
    popd
}
