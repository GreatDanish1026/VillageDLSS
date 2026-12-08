REFramework (MIT, LICENSE.txt), bundled because frame generation needs a REFramework newer than the
stable release v1.5.9.1 (2025-03-05): that release keeps render targets for only three back buffers,
and frame generation's swapchain has six, so its own overlay crashes the game ("Fatal D3D error (7)").
Fixed in REFramework 63f3b85c / 7e3df90f (2025-03-06/07), in nightly builds only.

`dinput8.dll` (not in git) is from REFramework nightly 01467
(https://github.com/praydog/REFramework-nightly/releases/tag/nightly-01467-2463061542085daa3f2e57ac501976818956da7a),
asset `REFramework.zip` (the monolithic build for every supported RE Engine game), revision
2463061542085daa3f2e57ac501976818956da7a, SHA-256
8e9b9d097a49811b4a826e821e3529534947afcc0933769aecf178cda781103e. Only `dinput8.dll` is used (the
zip's VR files aren't needed).
