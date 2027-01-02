// Finds chips and their flash routines in CMSIS packs.
#pragma once
#include "probe/flash.h"

#include <QByteArray>
#include <QString>
#include <QStringList>
#include <vector>

struct Chip {
    QString name, vendor;
    QString pack; // a .pack file, or the folder of an unpacked one. For registerDescription() also an SVD file
    bool operator==(const Chip &) const = default;
};

// Our own, the packs of pyOCD and of Arm's tools, and `extra` files. Of several versions of a pack, only
// the newest.
QStringList findPacks(const QStringList &extra = {});
std::vector<Chip> chipsIn(const QString &pack); // throws
// Throws if there are none that work.
std::vector<probe::FlashAlgorithm> flashAlgorithms(const Chip &chip);
// The description of its registers, for readRegisterMap(). Throws if there is none.
QByteArray registerDescription(const Chip &chip);
// One that the app itself has the routines for, such as "ESP32-C6".
Chip ownChip(const QString &name);
