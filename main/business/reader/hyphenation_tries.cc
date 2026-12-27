// Stub for SD-backed Liang hyphenation (0 KB flash overhead).
// Place any hypher .bin trie from Monoleaf's hyphenation/ folder (en.bin, it.bin, fr.bin, es.bin, de.bin, ...)
// on the microSD card at metalio/e-ink/hyphenation/<code>.bin.
#include "business/reader/hyphenation.h"

ReaderHyphPatterns ReaderBuiltinHyphPatterns(const char[3]) {
    return {};
}
