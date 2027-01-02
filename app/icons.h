// Simple icons in the colour of the text, for what the system's theme may have none for. Windows
// has few, and a button without one is smaller than the others.
#pragma once
#include <QIcon>

enum class Drawn { Spectrum, Tasks, Source, Terminal, Profile, Events, Chip, Breakpoint, Over, Into, Out, Instruction, Program, Export, Serve, Snapshot, Markers, Statistics };

QIcon drawnIcon(Drawn what);
