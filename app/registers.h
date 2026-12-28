// The peripheral registers of a chip, from a CMSIS-SVD file.
#pragma once
#include <QByteArray>
#include <QString>
#include <cstdint>
#include <vector>

struct RegisterMap {
    struct Value {
        uint32_t value;
        QString name, description;
    };
    struct Field {
        QString name, description;
        uint8_t bit = 0, width = 1;
        bool readable = true, writable = true;
        // What to write to leave it alone while another field is changed: what it holds, or
        // always the same, as in flags that writing a 1 clears.
        enum class Keep : uint8_t { AsRead, Zero, One } keep = Keep::AsRead;
        int values = -1; // index into RegisterMap::values, if they have names
        uint32_t mask() const { return (width >= 32 ? ~0u : (1u << width) - 1) << bit; }
    };
    struct Register {
        QString name, description;
        uint32_t address = 0;
        uint8_t size = 4; // bytes: 1, 2 or 4. It must be accessed as a whole
        bool readable = true, writable = true;
        bool readChanges = false; // reading does something, such as clearing a flag
        std::vector<Field> fields; // from bit 0 up
    };
    struct Peripheral {
        QString name, description;
        uint32_t base = 0;
        std::vector<Register> registers; // in order of address
    };
    std::vector<Peripheral> peripherals; // by name
    std::vector<std::vector<Value>> values;
};

// Throws std::runtime_error if it cannot be read.
RegisterMap readRegisterMap(const QByteArray &svd);

// What to write to a register that holds `now`, to change one field and nothing else.
uint32_t withField(const RegisterMap::Register &r, const RegisterMap::Field &field, uint32_t now, uint32_t value);
