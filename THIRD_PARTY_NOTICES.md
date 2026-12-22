# Third-party notices

## Basic Pitch (Spotify)

MIDI Clone's audio-to-MIDI conversion uses the note-detection model from
[Basic Pitch](https://github.com/spotify/basic-pitch), Copyright 2022 Spotify AB,
licensed under the Apache License, Version 2.0. The full licence and notice are in
`ThirdParty/basic-pitch/LICENSE` and `ThirdParty/basic-pitch/NOTICE`.

Change made: the model (`nmp.onnx`, ICASSP 2022) was converted with
`Tools/model/export_basic_pitch.py` into MIDI Clone's own format
(`Source/Audio/basic_pitch.mcnn`) and is run by MIDI Clone's built-in runner
(`Source/Audio/MiniOnnx.cpp`). The weights are unchanged.

The approach of running Basic Pitch inside a JUCE plugin follows
[NeuralNote](https://github.com/DamRsn/NeuralNote) (Apache-2.0); no NeuralNote code is included.

## JUCE

Built with JUCE (AGPLv3 or JUCE's commercial licences).
