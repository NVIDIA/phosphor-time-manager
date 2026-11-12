#################################################################################
# Enforce the test dependencies when tests are enabled
gtest = dependency(
    'gtest',
    main: true,
    disabler: true,
    required: get_option('tests'),
)
gmock = dependency('gmock', required: get_option('tests'))

##################################################################################
# declare the test sources
test_list = [
    'TestBmcEpoch.cpp',
    'TestManager.cpp',
    'TestUtils.cpp',
    'mocked_property_change_listener.hpp',
]

###################################################################################
# Run the tests
foreach tests : test_list
    test_name = tests.split('.')[0]
    test(
        test_name,
        executable(
            test_name,
            tests,
            include_directories: ['.', '../'],
            link_with: libtimemanager,
            dependencies: [gtest, gmock] + deps,
        ),
    )
endforeach


###################################################################
# hmc-time-sync: Redfish body interpretation and the per-run decision
# (header-only). The tool's own build requires nlohmann_json; the test
# only uses it when present so other test builds need not install it.
nlohmann_json_test_dep = dependency(
    'nlohmann_json',
    include_type: 'system',
    required: false,
)
if nlohmann_json_test_dep.found()
    test(
        'TestHmcTimeSyncParse',
        executable(
            'TestHmcTimeSyncParse',
            'TestHmcTimeSyncParse.cpp',
            include_directories: ['.', '../'],
            implicit_include_directories: false,
            dependencies: [gtest, gmock, nlohmann_json_test_dep],
        ),
    )
endif
