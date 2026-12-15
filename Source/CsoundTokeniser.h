#pragma once

#include <JuceHeader.h>

/**
    Syntax highlighting per il codice Csound (.orc / .sco / .csd).

    La lista di keyword/opcode e' scritta a mano ma copre un sottoinsieme
    molto ampio degli opcode standard di Csound (generatori, inviluppi,
    filtri, delay/riverbero, spazializzazione, FFT/phase vocoder, granular,
    physical modelling, MIDI, tabelle, file I/O, stringhe, utility). Non e'
    esaustiva al 100% (Csound ha centinaia di opcode aggiuntivi via plugin
    di terze parti): un miglioramento futuro possibile e' interrogare a
    runtime la libreria Csound collegata con csoundNewOpcodeList() per
    generare questa lista dinamicamente, cosi' l'editor resta sempre
    allineato alla versione/ai plugin realmente installati.
*/
class CsoundTokeniser final : public juce::CodeTokeniser
{
public:
    CsoundTokeniser();

    int readNextToken (juce::CodeDocument::Iterator& source) override;
    juce::CodeEditorComponent::ColourScheme getDefaultColourScheme() override;

    /** Stessa struttura di getDefaultColourScheme (chiara), per l'editor
        con sfondo scuro (Config > Dark Editor). */
    static juce::CodeEditorComponent::ColourScheme getDarkColourScheme();

    enum TokenType
    {
        tokenType_default = 0,
        tokenType_comment,
        tokenType_keyword,
        tokenType_opcode,
        tokenType_identifier,
        tokenType_number,
        tokenType_string,
        tokenType_preprocessor,
        tokenType_punctuation,
        tokenType_userOpcode,    // UDO dichiarate nel file (opcode Nome, ...)
        tokenType_invalid        // testo che Csound non accetta li' (/* */ in <CsOptions>)
    };

    /** Righe (indici 0-based, fine esclusa) DENTRO i blocchi <CsOptions>
        del documento: li' Csound non riconosce i commenti a blocco, che
        vengono colorati come tokenType_invalid. CsoundCodeEditor le
        ricalcola quando il testo cambia. Restituisce true se sono cambiate. */
    bool setOptionLines (const juce::Array<juce::Range<int>>& lines);

    /** Nomi delle UDO del documento (CsoundCodeEditor li rilegge quando il
        testo cambia): colorati come tokenType_userOpcode. Restituisce true
        se l'elenco e' cambiato (bisogna ricolorare). */
    bool setUserOpcodes (const juce::StringArray& names);

private:
    static bool isIdentifierStart (juce::juce_wchar c) noexcept;
    static bool isIdentifierBody  (juce::juce_wchar c) noexcept;
    static void skipToEndOfLine   (juce::CodeDocument::Iterator& source);
    static void skipBlockComment  (juce::CodeDocument::Iterator& source);

    juce::StringArray keywords;
    juce::StringArray opcodes;
    juce::StringArray userOpcodes;
    juce::Array<juce::Range<int>> optionLines;

    bool isOptionLine (int line) const noexcept;
};
