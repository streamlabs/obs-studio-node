# libobs via node bindings
This library intends to provide bindings to obs-studio's internal library, named libobs accordingly, for the purpose of using it from a node runtime.
Windows, macOS, and Linux (X11/XWayland, plus capture-only native Wayland) are supported.

# Building

## Prerequisites
You will need to have the following installed:

* Git
* [Node.js](https://nodejs.org/en/)
* [Yarn](https://yarnpkg.com/en/docs/install#windows-stable)
* [CMake](https://cmake.org/)

### Windows
Building on windows requires additional software:

* [Visual Studio 2019 or 2022](https://visualstudio.microsoft.com/)
* [Windows SDK](https://developer.microsoft.com/en-us/windows/downloads/windows-10-sdk) (may be installed by Visual Studio 2022 Installer)

### Example Build
We use a flexible cmake script to be as broad and generic as possible in order to prevent the need to constantly manage the cmake script for custom uses, while also providing sane defaults. It follows a pretty standard cmake layout and you may execute it however you want.

Example:
```
yarn install
git submodule update --init --recursive
mkdir build
cd build
cmake .. -G"Visual Studio 17 2022" -A x64 -DCMAKE_PREFIX_PATH=%CD%/libobs-src/cmake/
cmake --build . --target install --config RelWithDebInfo
```

This will will download any required dependencies, build the module, and then place it in an archive compatible with npm or yarn that you may specify in a given package.json.

If you are testing a local libobs development package that was built before it bundled its public development dependencies, pass those dependency package prefixes with `OSN_LIBOBS_DEPENDENCY_PREFIX_PATH`. For example:

```
cmake .. -G"Visual Studio 17 2022" -A x64 -DCMAKE_PREFIX_PATH=%CD%/libobs-src/cmake/ -DOSN_LIBOBS_DEPENDENCY_PREFIX_PATH=D:/path/to/obs/.deps/obs-deps-2025-08-23sl2-x64
```

### Mac
Building on Mac requires Xcode.

Example (this assumes desktop repo is also installed in same parent folder and attempts to build a test developer app bundle so you can see browser sources, etc):
```
yarn install
git submodule update --init --recursive
mkdir build
cd build
cmake .. -DCMAKE_INSTALL_PREFIX=/Users/<you>/streamlabs/desktop/node_modules/obs-studio-node/OSN.app/distribute/obs-studio-node -DCMAKE_OSX_ARCHITECTURES=arm64 -G Xcode
cmake --build . --target install --config RelWithDebInfo
```
Note, the only gotcha is that if you later run `yarn package:mac-arm64` command in the desktop folder instead, then you should remove *OSN.app* from the `CMAKE_INSTALL_PREFIX` path. This is because the electron-builder scripts will throw an error this is not a fully formed app bundle during codesign.

### Linux

Linux builds use the system C++ toolchain, CMake, X11/XRandR development headers, and a libobs development package built from Streamlabs' OBS fork. Stock upstream libobs packages do not provide the Streamlabs-specific APIs used by this project, so they are only useful for compile checks and cannot produce a working `obs64` executable.

Install the basic build dependencies on Debian/Ubuntu with:

```
sudo apt-get install build-essential cmake ninja-build pkg-config libcurl4-openssl-dev libx11-dev libxrandr-dev libwayland-dev
```

Configure with a `LibObsConfig.cmake` package that points at the Streamlabs libobs build:

```
yarn install
git submodule update --init --recursive
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_INSTALL_PREFIX=/path/to/install \
  -DCMAKE_PREFIX_PATH=/path/to/libobs/cmake
cmake --build build --target install
```

Linux rendering currently embeds through X11/XWayland (`OBS_NIX_PLATFORM_X11_EGL`). Native Wayland can be selected explicitly with `OSN_NIX_PLATFORM=wayland` for capture-only or headless use when the Streamlabs libobs package was built with `ENABLE_WAYLAND=ON`; it is not selected automatically because libobs does not expose a runtime capability query for its Wayland graphics backend. Native Wayland display embedding remains unsupported because Wayland surfaces are process-local objects and cannot be consumed by the separate `obs64` process as an embedded child of an Electron window. Attempting to create an embedded preview in native Wayland mode fails explicitly rather than misinterpreting the X11 handle.

Linux display capture, audio, and camera sources are provided by the corresponding OBS Linux plugins (PipeWire/xdg-desktop-portal, PulseAudio/V4L2, or X11 capture) when those plugins are present in the libobs package. Browser sources require Streamlabs' `obs-browser` plugin and a matching Linux CEF 6533 runtime; build libobs with `ENABLE_BROWSER=ON`, `CEF_ROOT_DIR` pointing at the CEF binary distribution, and nlohmann_json 3.11 or newer, then package `obs-browser.so`, `obs-browser-page`, the CEF runtime libraries/resources, and the browser plugin data with the libobs plugins.

Linux Crashpad support is optional because Streamlabs does not publish a prebuilt Linux Crashpad artifact. Build the upstream Chromium Crashpad artifact layout with `ci/build-crashpad-linux.sh [workdir] [output-dir]`, then configure obs-studio-node with `-DOSN_ENABLE_CRASHPAD=ON -DOSN_CRASHPAD_ROOT=<output-dir>`. The installed package then contains `crashpad_handler`, `crashpad_database_util`, and `crashpad_http_upload` beside the package root; `obs64` starts `crashpad_handler` when a crash server URL is supplied by the host application. Ubuntu 22.04 requires `generate-ninja`, `ninja-build`, `clang-15`, `zlib1g-dev`, and `libstdc++-12-dev` for the compatibility build path.

### Custom OBS Build
By default, we download a pre-built version of libobs if none is specified. However, this pre-built version may not be what you want to use or maybe you're testing a new obs feature.

You may specify a custom archive of your own. However, some changes need to be made to obs-studio's default configuration before building:

* `ENABLE_SCRIPTING` must be set to `false`
* `ENABLE_UI` must be set to `false`
* `QTDIR` should *not* be specified as it is not used.

If you don't know how to build obs-studio from source, you may find instructions [here](https://github.com/obsproject/obs-studio/wiki/Install-Instructions#windows-build-directions).


#### cppcheck 

Install cppcheck from http://cppcheck.sourceforge.net/ and add cppcheck folder to PATH 
To run check from command line:  
```
cd build 
cmake --build . --target CPPCHECK
```

Also target can be built from Visula Studio. 
Report output format set as compatible and navigation to file:line posiible from build results panel.  

Some warnings suppressed in files `obs-studio-client/cppcheck_suppressions_list.txt` and `obs-studio-server/cppcheck_suppressions_list.txt`.

#### Clang Analyzer 

`Ninja` and `LLVM` have to be installed in system. Warning: depot_tool have broken ninja.  
To make build open `cmd.exe`. 


```
mkdir build_clang
cd build_clang

"c:\Program Files (x86)\Microsoft Visual Studio 14.0\VC\bin\amd64\vcvars64.bat"
 
set CCC_CC=clang-cl
set CCC_CXX=clang-cl
set CC=ccc-analyzer.bat
set CXX=c++-analyzer.bat
#set CCC_ANALYZER_VERBOSE=1

#make ninja project 
cmake  -G "Ninja" -DCLANG_ANALYZE_CONFIG=1 -DCMAKE_INSTALL_PREFIX:PATH=""  -DCMAKE_LINKER=lld-link -DCMAKE_BUILD_TYPE="Debug"   -DCMAKE_SYSTEM_NAME="Generic" -DCMAKE_MAKE_PROGRAM=ninja.exe ..

#try to build and "fix" errors 
ninja.exe 

#clean build to scan 
ninja.exe clean 

scan-build --keep-empty -internal-stats -stats -v -v -v -o check ninja.exe
```
Step with `"fixing"` errors is important as code base and especially third-party code are not ready to be build with clang. And files which failed to compile will not be scanned for errors.

#### Generated JS surface (`js/module.{js,d.ts}`)

`js/module.ts` is the source of truth. `js/module.js` and `js/module.d.ts` (and the `index.*` / `type_check.*` siblings) are tsc outputs of `js/tsconfig.json` — the npm package ships them as-is, so they're committed. Regenerate with `yarn build:javascript`. `yarn local:build` already chains it. CI rejects stale outputs via `.github/workflows/check-js-generated.yml` (`ci/check-js-generated.sh`).

### Tests

The tests for obs studio node are written in Typescript and use Mocha as test framework, with electron-mocha pacakage to make Mocha run in Electron, and Chai as assertion framework.

You need to build obs-studio-node in order to run the tests. You can build it any way you want, just be sure to use `CMAKE_INSTALL_PREFIX` to install obs-studio-node in a folder of your choosing. The tests use this variable to know where the obs-studio-node module is. Since we use our own fork of Electron, you also need to create an environment variable called `ELECTRON_PATH` pointing to where the Electron binary is in the node_modules folder after you run `yarn install`. Below are three different ways to build obs-studio-node:

#### Terminal commands
In obs-studio-node root folder:
1. `yarn install`
2. `git submodule update --init --recursive --force`
3. `mkdir build`
4. `cmake -Bbuild -H. -G"Visual Studio 16 2019" -A x64 -DCMAKE_INSTALL_PREFIX="path_of_your_choosing"`
5. `cmake --build build --target install`

#### Terminal using package.json scripts
In obs-studio-node root folder:
1. `mkdir build`
2. `yarn local:config`
3. `yarn local:build`
4. Optional: To clean build folder to repeat the steps 2 to 3 again do `yarn local:clean`

#### CMake GUI
1. `yarn install`
2. Create a build folder in obs-studio-node root
3. Open CMake GUI
4. Put obs-studio-node project path in `Where is the source code:` box
5. Put path to build folder in `Where to build the binaries:` box
6. Click `Configure`
7. Change CMAKE_INSTALL_PREFIX to a folder path of your choosing
8. Click `Generate`
9. Click `Open Project` to open Visual Studio and build the project there

#### Running tests
Some tests interact with Twitch and we use a user pool service to get users but in case we are not able to fetch a user from it, we use the stream key provided by an environment variable. Create an environment variable called SLOBS_BE_STREAMKEY with the stream key of a Twitch account of your choosing.

* To run all the tests do `yarn run test` 
* To run only run one test do `yarn run test --grep describe_name_value` where `describe_name_value` is the name of the test passed to the describe call in each test file. Examples: `yarn run test --grep nodeobs_api` or `yarn run test -g "Start streaming"`

#### Debugging tests
If you wish to debug a specific test change the wildcard character to the name of your test (for ex, change `*.ts` into `test_nodeobs_api.ts`) in your launch.json:
```
{
    "version": "0.2.0",
    "configurations": [
        {
            "type": "node",
            "request": "launch",
            "name": "Debug Electron-Mocha Tests",
            "program": "${workspaceFolder}/node_modules/electron-mocha/bin/electron-mocha",
            "args": [
                "-r",
                "ts-node/register",
                "${workspaceFolder}/tests/osn-tests/src/*.ts"
            ],
            "cwd": "${workspaceFolder}",
            "env": {
                "ELECTRON_ENABLE_LOGGING": "true"
            },
            "outputCapture": "std", // Enables capturing test output directly
            "internalConsoleOptions": "openOnSessionStart",
            "skipFiles": ["<node_internals>/**"] // Avoid stepping into Electron internals
        }
    ]
}
```
