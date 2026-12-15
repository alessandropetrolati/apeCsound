#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "csound_graph_display.h" // callback grafici (vedi compileAndStart)
#include "cwindow.h"
#include <cstdlib>

#if APECSOUND_WITH_OSC
// Vedi compileAndStart e scripts/build_csound_static_macos.sh (sezione 3b).
extern "C" int32_t apecsound_register_osc_opcodes (CSOUND* csound);
#endif
#include <cstring>
#include <cmath>
#include <algorithm>
#include <limits>
#include <regex>
#include "CsoundNavigation.h" // stripComments (scansione lineare, niente regex)
#include <map>
#include <set>
#include <functional>

namespace
{
    // Csound e' linkata STATICAMENTE con tutti gli opcode nel core (vedi
    // CsoundDynamicLib.h, build con BUILD_PLUGINS=OFF): nessuna cartella di
    // plugin .dylib da caricare. Passiamo comunque a csoundCreate() una
    // cartella VUOTA come opcodedir, altrimenti Csound userebbe la sua
    // cartella di default (es. /usr/local/lib/csound/plugins64-7.0 o
    // OPCODE7DIR) e, se sulla macchina c'e' un Csound installato, caricherebbe
    // i SUOI plugin dinamici dentro il nostro processo - versione diversa,
    // crash garantito prima o poi. La cartella vuota la creiamo noi.
    juce::String getEmbeddedOpcodeDir()
    {
        auto dir = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("apeCsound-no-plugins");
        dir.createDirectory();
        const auto path = dir.getFullPathName();

        // BUG (crash in AU/VST3 su Mac con un Csound installato a parte):
        // oltre all'opcodedir, csoundLoadModules() aggiunge SEMPRE la
        // cartella dei plugin dell'utente - ~/Library/csound/7.0/plugins64 su
        // macOS, %LOCALAPPDATA%\csound\7.0\plugins64 su Windows,
        // ~/.local/lib/csound/7.0/plugins64 su Linux - o CS_USER_PLUGINDIR se
        // impostata. I plugin che trova li' sono compilati per un ALTRO
        // Csound: caricati nel nostro (statico) registrano opcode con una
        // struttura diversa e il motore crolla gia' alla prima compilazione
        // (segfault in get_opcode_short_name, visto con auval). Se
        // CS_USER_PLUGINDIR e' impostata, Csound usa quella AL POSTO della
        // cartella di default: la puntiamo alla stessa cartella vuota.
       #if JUCE_WINDOWS
        _putenv_s ("CS_USER_PLUGINDIR", path.toRawUTF8());
       #else
        setenv ("CS_USER_PLUGINDIR", path.toRawUTF8(), 1);
       #endif
        return path;
    }

    // Callback grafici di Csound -> pannello "Graphs" (CsoundGraphStore).
    // windid del WINDAT = indice dello slot + 1 (0 = nessuno slot libero).
    CsoundGraphStore* graphStoreOf (CSOUND* cs)
    {
        auto* p = static_cast<CsoundAudioProcessor*> (CsoundAPI::csoundGetHostData (cs));
        return p != nullptr ? &p->getGraphStore() : nullptr;
    }

    void makeGraphCallback (CSOUND* cs, WINDAT* w, const char*)
    {
        if (auto* store = graphStoreOf (cs))
            w->windid = (uintptr_t) store->open (w->caption);
    }

    void drawGraphCallback (CSOUND* cs, WINDAT* w)
    {
        if (w == nullptr || w->windid == 0)
            return;
        if (auto* store = graphStoreOf (cs))
            store->draw ((int) w->windid, w->fdata, (int) w->npts,
                         (double) (w->oabsmax > 0 ? w->oabsmax : w->absmax), (int) w->polarity);
    }

    void killGraphCallback (CSOUND*, WINDAT* w)
    {
        if (w != nullptr)
            w->windid = 0;
    }
}

CsoundAudioProcessor::CsoundAudioProcessor()
    : juce::AudioProcessor (BusesProperties()
                                 .withInput  ("Input",  juce::AudioChannelSet::stereo(), true)
                                 .withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
      apvts (*this, nullptr, "PARAMETERS", createChannelParamLayout())
{
    // Svuotamento periodico della coda dei messaggi Csound, filtrata (vedi
    // il commento sul filtro della consolle in PluginProcessor.h).
    for (auto& v : syncFromCsound)
        v.store (-1.0f);

    for (auto& b : pendingBuffers)
        b.reset (new PendingMessage[(size_t) kMaxPendingMessages]);

    startTimer (kMessageFlushIntervalMs);

    // Ftable dal vivo nel pannello Graphs (vedi refreshFtableGraphs).
    graphStore.onLiveRefresh = [this] { refreshFtableGraphs(); };

    for (int i = 0; i < kMaxBusChannels; ++i)
        hostOutputIndex[(size_t) i] = hostInputIndex[(size_t) i] = i; // identita' finche' non c'e' un layout

    // Le DUE cronologie di undo (quella interna di CodeDocument e quella
    // condivisa con il pannello Parametri) sono accoppiate uno-a-uno da
    // CodeEditTransactionProxy (vedi PluginEditor.cpp): ogni proxy nella
    // cronologia condivisa corrisponde a UNA transazione del document, e
    // l'undo di un proxy fa undo della transazione "corrente" del document.
    // Il limite di default di juce::UndoManager (30000 unita', dove un
    // inserimento di testo vale text.length() + 32) faceva scartare al
    // document le transazioni piu' vecchie - bastava un Load/Paste di un
    // .csd di 20-30 KB - mentre i proxy corrispondenti restavano nella
    // cronologia condivisa: da li' in poi ogni Undo annullava la transazione
    // SBAGLIATA ("l'undo si incasina e perde la history"). Nessun limite
    // su entrambe: la memoria e' quella del testo digitato, trascurabile.
    codeDocument.getUndoManager().setMaxNumberOfStoredUnits (std::numeric_limits<int>::max(), 0);
    sessionUndoManager.setMaxNumberOfStoredUnits (std::numeric_limits<int>::max(), 0);
    // Template iniziale con i suoi parametri (<apeCsoundParams>): stesso
    // percorso di Load/Initialize. Solo dati (slot + testo), nessuna
    // notifica all'host: i valori ai default li applica l'editor/il
    // ripristino dello stato, qui restano quelli iniziali dell'APVTS.
    if (! loadSessionStructureAndCode (defaultCsdText()))
        csdText = defaultCsdText();
}

CsoundAudioProcessor::~CsoundAudioProcessor()
{
    // Per primo: le callAsync gia' in coda non devono piu' toccare `this`
    // (vedi aliveFlag in PluginProcessor.h).
    aliveFlag->store (false);
    stopTimer(); // filtro della consolle (vedi flushPendingMessages)
    stopEngine();
}

//==============================================================================
// --- ChannelHostParameter (vedi il commento in PluginProcessor.h) ---------
ChannelHostParameter::ChannelHostParameter (CsoundAudioProcessor& ownerProcessor, int slotIndex,
                                             const juce::ParameterID& paramID, juce::String defaultName)
    : juce::AudioParameterFloat (paramID, defaultName, juce::NormalisableRange<float> (0.0f, 1.0f), 0.0f),
      owner (ownerProcessor),
      index (slotIndex),
      fallbackName (std::move (defaultName))
{
}

juce::String ChannelHostParameter::getName (int maximumStringLength) const
{
    const auto slot = owner.getChannelParamSlot (index);
    const auto& displayName = slot.channelName.isNotEmpty() ? slot.channelName : fallbackName;
    return displayName.substring (0, maximumStringLength);
}

juce::String ChannelHostParameter::getText (float normalisedValue, int maximumStringLength) const
{
    const auto slot = owner.getChannelParamSlot (index);
    const double real = CsoundAudioProcessor::denormalizeChannelParam (slot, normalisedValue);
    const juce::String text (real, 3);

    // Convenzione JUCE (vedi AudioParameterFloat::getText): maximumStringLength
    // <= 0 significa "nessun limite", NON "lunghezza zero" - troncare sempre
    // e incondizionatamente con .substring(0, maximumStringLength) produceva
    // una stringa VUOTA ogni volta che il chiamante passa 0, che e' esattamente
    // cio' che juce::SliderParameterAttachment fa per il suo textFromValueFunction
    // (vedi juce_ParameterAttachments.cpp: "param.getText (..., 0)") - la vera
    // causa del valore "invisibile" nello slider della tab UI, niente a che
    // fare con i colori rincorsi finora.
    return maximumStringLength > 0 ? text.substring (0, maximumStringLength) : text;
}

float ChannelHostParameter::getValueForText (const juce::String& text) const
{
    const auto slot = owner.getChannelParamSlot (index);
    return CsoundAudioProcessor::normalizeChannelParam (slot, text.getDoubleValue());
}

float ChannelHostParameter::getDefaultValue() const
{
    const auto slot = owner.getChannelParamSlot (index);
    return CsoundAudioProcessor::normalizeChannelParam (slot, (double) slot.defaultValue);
}

//==============================================================================
// --- IntHostParameter (vedi il commento in PluginProcessor.h) ------------
IntHostParameter::IntHostParameter (CsoundAudioProcessor& ownerProcessor, int slotIndex,
                                     const juce::ParameterID& paramID, juce::String defaultName)
    : juce::AudioParameterInt (paramID, defaultName, 0, CsoundAudioProcessor::intHostRangeMax, 0),
      owner (ownerProcessor),
      index (slotIndex),
      fallbackName (std::move (defaultName))
{
}

juce::String IntHostParameter::getName (int maximumStringLength) const
{
    const auto slot = owner.getIntParamSlot (index);
    const auto& displayName = slot.channelName.isNotEmpty() ? slot.channelName : fallbackName;
    return displayName.substring (0, maximumStringLength);
}

juce::String IntHostParameter::getText (float normalisedValue, int maximumStringLength) const
{
    const auto slot = owner.getIntParamSlot (index);
    const int real = CsoundAudioProcessor::denormalizeIntParam (slot, normalisedValue);
    const juce::String text (real);

    // Stessa convenzione di ChannelHostParameter::getText sopra: 0 = nessun
    // limite, non lunghezza zero.
    return maximumStringLength > 0 ? text.substring (0, maximumStringLength) : text;
}

float IntHostParameter::getValueForText (const juce::String& text) const
{
    const auto slot = owner.getIntParamSlot (index);
    return CsoundAudioProcessor::normalizeIntParam (slot, text.getDoubleValue());
}

float IntHostParameter::getDefaultValue() const
{
    const auto slot = owner.getIntParamSlot (index);
    return CsoundAudioProcessor::normalizeIntParam (slot, (double) slot.defaultValue);
}

//==============================================================================
// --- BoolHostParameter (vedi il commento in PluginProcessor.h) -----------
BoolHostParameter::BoolHostParameter (CsoundAudioProcessor& ownerProcessor, int slotIndex,
                                       const juce::ParameterID& paramID, juce::String defaultName)
    : juce::AudioParameterBool (paramID, defaultName, false),
      owner (ownerProcessor),
      index (slotIndex),
      fallbackName (std::move (defaultName))
{
}

juce::String BoolHostParameter::getName (int maximumStringLength) const
{
    const auto slot = owner.getBoolParamSlot (index);
    const auto& displayName = slot.channelName.isNotEmpty() ? slot.channelName : fallbackName;
    return displayName.substring (0, maximumStringLength);
}

float BoolHostParameter::getDefaultValue() const
{
    const auto slot = owner.getBoolParamSlot (index);
    return slot.startsOn() ? 1.0f : 0.0f;
}

//==============================================================================
// --- ChoiceHostParameter (vedi il commento in PluginProcessor.h) ---------
ChoiceHostParameter::ChoiceHostParameter (CsoundAudioProcessor& ownerProcessor, int slotIndex,
                                           const juce::ParameterID& paramID, juce::String defaultName,
                                           const juce::StringArray& placeholderChoices, int defaultChoiceIndex)
    : juce::AudioParameterChoice (paramID, defaultName, placeholderChoices, defaultChoiceIndex),
      owner (ownerProcessor),
      index (slotIndex),
      fallbackName (std::move (defaultName))
{
}

juce::String ChoiceHostParameter::getName (int maximumStringLength) const
{
    const auto slot = owner.getChoiceParamSlot (index);
    const auto& displayName = slot.channelName.isNotEmpty() ? slot.channelName : fallbackName;
    return displayName.substring (0, maximumStringLength);
}

juce::String ChoiceHostParameter::getText (float normalisedValue, int maximumStringLength) const
{
    // Stessa logica con cui AudioParameterChoice::getText ricava l'indice da
    // un valore normalizzato (round (x * (numChoices - 1))), ma l'etichetta
    // mostrata e' quella VERA dello slot corrente (con fallback "Option N"),
    // non la stringa segnalibro passata al costruttore.
    const auto slot = owner.getChoiceParamSlot (index);
    const int numChoices = choices.size();
    const int optionIndex = juce::jlimit (0, numChoices - 1,
                                           juce::roundToInt (normalisedValue * (float) (numChoices - 1)));
    const auto label = CsoundAudioProcessor::getChoiceOptionLabel (slot, optionIndex);

    // Stessa convenzione di ChannelHostParameter::getText sopra: 0 = nessun
    // limite, non lunghezza zero.
    return maximumStringLength > 0 ? label.substring (0, maximumStringLength) : label;
}

float ChoiceHostParameter::getDefaultValue() const
{
    const auto slot = owner.getChoiceParamSlot (index);
    const int numChoices = choices.size();

    if (numChoices <= 1)
        return 0.0f;

    const int clampedIndex = juce::jlimit (0, numChoices - 1, slot.defaultIndex);
    return (float) clampedIndex / (float) (numChoices - 1);
}

// --- 64 "macro" parametri host <-> canali Csound --------------------------
// (vedi il commento su ChannelParamSlot in PluginProcessor.h per il perche'
// di questo disegno: parametro apvts sempre 0..1 fisso, metadata reali solo
// qui).
juce::String CsoundAudioProcessor::getChannelParamID (int index)
{
    // Zero-padded ("chanParam01") solo per leggibilita' in un eventuale
    // dump/debug dello stato salvato - l'host la tratta come stringa
    // opaca, non ne deduce un ordine.
    return "chanParam" + juce::String (index + 1).paddedLeft ('0', 2);
}

juce::AudioProcessorValueTreeState::ParameterLayout CsoundAudioProcessor::createChannelParamLayout()
{
    // Non-static per poter passare *this a ChannelHostParameter (vedi nota
    // nel .h): chiamata dal costruttore, nel member-init-list, prima che
    // channelParamSlots sia costruito - va bene perche' nessuno lo legge
    // ancora a questo punto, solo piu' avanti (getName/getText chiamati
    // dall'host dopo la costruzione completa).

    std::vector<std::unique_ptr<juce::RangedAudioParameter>> params;
    params.reserve ((size_t) numChannelParams);

    for (int i = 0; i < numChannelParams; ++i)
    {
        // ID e range apvts restano FISSI ("chanParamNN", 0..1): e' quello
        // che l'host automatizza/salva. Il nome mostrato e il testo del
        // valore (getName/getText, sopra in ChannelHostParameter) seguono
        // invece lo slot corrente, quindi SI aggiornano quando l'utente
        // rinomina il canale o cambia range/skew/increment nell'editor dei parametri
        // - senza bisogno di ricreare il parametro.
        params.push_back (std::make_unique<ChannelHostParameter> (
            *this, i,
            juce::ParameterID (getChannelParamID (i), 1),
            "Float " + juce::String (i + 1)));
    }

    // --- 32 parametri interi, stesso schema dei float ma senza skew/increment
    //     (vedi IntParamSlot in PluginProcessor.h) -----------------------------
    for (int i = 0; i < numIntParams; ++i)
    {
        params.push_back (std::make_unique<IntHostParameter> (
            *this, i,
            juce::ParameterID (getIntParamID (i), 1),
            "Int " + juce::String (i + 1)));
    }

    // --- 32 parametri booleani, stesso schema (vedi BoolParamSlot in
    //     PluginProcessor.h) ------------------------------------------------
    for (int i = 0; i < numBoolParams; ++i)
    {
        params.push_back (std::make_unique<BoolHostParameter> (
            *this, i,
            juce::ParameterID (getBoolParamID (i), 1),
            "Bool " + juce::String (i + 1)));
    }

    // --- 16 parametri a scelta multipla, stesso schema (vedi ChoiceParamSlot
    //     in PluginProcessor.h) ---------------------------------------------
    // Scelte segnalibro ("1".."maxChoiceOptions"): MAI mostrate all'host,
    // servono solo a dare ad AudioParameterChoice un numero di opzioni
    // valido e fisso - ChoiceHostParameter::getText sovrascrive sempre con
    // l'etichetta vera dello slot (vedi sopra).
    juce::StringArray placeholderChoices;
    for (int c = 0; c < maxChoiceOptions; ++c)
        placeholderChoices.add (juce::String (c + 1));

    for (int i = 0; i < numChoiceParams; ++i)
    {
        params.push_back (std::make_unique<ChoiceHostParameter> (
            *this, i,
            juce::ParameterID (getChoiceParamID (i), 1),
            "Choice " + juce::String (i + 1),
            placeholderChoices, 0));
    }

    return { params.begin(), params.end() };
}

CsoundAudioProcessor::ChannelParamSlot CsoundAudioProcessor::getChannelParamSlot (int index) const
{
    jassert (index >= 0 && index < numChannelParams);
    const juce::ScopedLock sl (channelParamSlotsLock);
    return channelParamSlots[(size_t) juce::jlimit (0, numChannelParams - 1, index)];
}

void CsoundAudioProcessor::noteHostChannelName (const juce::String& name)
{
    if (name.isEmpty())
        return;
    const juce::ScopedLock sl (hostTouchedChannelsLock);
    hostTouchedChannels.addIfNotAlreadyThere (name);
}

bool CsoundAudioProcessor::isTypedChannelLeftover (const juce::String& name, const juce::String& codeText) const
{
    {
        const juce::ScopedLock sl (hostTouchedChannelsLock);
        if (! hostTouchedChannels.contains (name))
            return false;   // creato dal codice (o da chn_k): mai un avanzo
    }
    if (isChannelNameUsedElsewhere (name, -1, -1))
        return false;       // e' ancora un parametro
    return ! codeText.contains ("\"" + name + "\"");   // il codice lo nomina: canale vero
}

void CsoundAudioProcessor::setChannelParamSlot (int index, const ChannelParamSlot& slot)
{
    jassert (index >= 0 && index < numChannelParams);

    if (index < 0 || index >= numChannelParams)
        return;

    {
        const juce::ScopedLock sl (channelParamSlotsLock);
        channelParamSlots[(size_t) index] = slot;
    }
    noteHostChannelName (slot.channelName);

    // ChannelHostParameter::getName/getText leggono lo slot al volo (niente
    // da aggiornare su di loro), ma l'host spesso mette in cache nome/testo
    // mostrati: questo e' il modo standard JUCE per dirgli di rileggerli
    // subito (il supporto effettivo varia da host a host).
    updateHostDisplay (juce::AudioProcessor::ChangeDetails().withParameterInfoChanged (true));
}

// --- 32 "macro" parametri host interi (vedi il commento su IntParamSlot in
// PluginProcessor.h) ---------------------------------------------------------
juce::String CsoundAudioProcessor::getIntParamID (int index)
{
    return "intParam" + juce::String (index + 1).paddedLeft ('0', 2);
}

CsoundAudioProcessor::IntParamSlot CsoundAudioProcessor::getIntParamSlot (int index) const
{
    jassert (index >= 0 && index < numIntParams);
    const juce::ScopedLock sl (intParamSlotsLock);
    return intParamSlots[(size_t) juce::jlimit (0, numIntParams - 1, index)];
}

void CsoundAudioProcessor::setIntParamSlot (int index, const IntParamSlot& slot)
{
    jassert (index >= 0 && index < numIntParams);

    if (index < 0 || index >= numIntParams)
        return;

    {
        const juce::ScopedLock sl (intParamSlotsLock);
        intParamSlots[(size_t) index] = slot;
    }
    noteHostChannelName (slot.channelName);

    updateHostDisplay (juce::AudioProcessor::ChangeDetails().withParameterInfoChanged (true));
}

int CsoundAudioProcessor::denormalizeIntParam (const IntParamSlot& slot, float normalized)
{
    normalized = juce::jlimit (0.0f, 1.0f, normalized);
    const int real = juce::roundToInt (juce::jmap ((double) normalized, 0.0, 1.0,
                                                     (double) slot.minValue, (double) slot.maxValue));
    return juce::jlimit (juce::jmin (slot.minValue, slot.maxValue), juce::jmax (slot.minValue, slot.maxValue), real);
}

float CsoundAudioProcessor::normalizeIntParam (const IntParamSlot& slot, double real)
{
    if (slot.maxValue == slot.minValue)
        return 0.0f;

    return (float) juce::jlimit (0.0, 1.0, juce::jmap (real, (double) slot.minValue, (double) slot.maxValue, 0.0, 1.0));
}

// --- 32 "macro" parametri host booleani (vedi il commento su BoolParamSlot
// in PluginProcessor.h) -----------------------------------------------------
juce::String CsoundAudioProcessor::getBoolParamID (int index)
{
    return "boolParam" + juce::String (index + 1).paddedLeft ('0', 2);
}

CsoundAudioProcessor::BoolParamSlot CsoundAudioProcessor::getBoolParamSlot (int index) const
{
    jassert (index >= 0 && index < numBoolParams);
    const juce::ScopedLock sl (boolParamSlotsLock);
    return boolParamSlots[(size_t) juce::jlimit (0, numBoolParams - 1, index)];
}

void CsoundAudioProcessor::setBoolParamSlot (int index, const BoolParamSlot& slot)
{
    jassert (index >= 0 && index < numBoolParams);

    if (index < 0 || index >= numBoolParams)
        return;

    bool eventsChanged = false;
    {
        const juce::ScopedLock sl (boolParamSlotsLock);
        const auto& old = boolParamSlots[(size_t) index];
        eventsChanged = old.eventLine != slot.eventLine || old.eventOffLine != slot.eventOffLine
                        || (slot.hasEvents() && old.channelName != slot.channelName);
        boolParamSlots[(size_t) index] = slot;
    }
    noteHostChannelName (slot.channelName);
    if (eventsChanged)
        markSlotEventsDirty();

    updateHostDisplay (juce::AudioProcessor::ChangeDetails().withParameterInfoChanged (true));
}

// --- 16 "macro" parametri host a scelta multipla (vedi il commento su
// ChoiceParamSlot in PluginProcessor.h) --------------------------------------
juce::String CsoundAudioProcessor::getChoiceParamID (int index)
{
    return "choiceParam" + juce::String (index + 1).paddedLeft ('0', 2);
}

juce::String CsoundAudioProcessor::getChoiceOptionLabel (const ChoiceParamSlot& slot, int optionIndex)
{
    if (optionIndex >= 0 && optionIndex < slot.optionLabels.size())
    {
        const auto& label = slot.optionLabels[optionIndex];
        if (label.isNotEmpty())
            return label;
    }

    // Richiesta esplicita: un'opzione che l'utente non ha rinominato deve
    // mostrare "<unassigned>", non piu' un generico "Option N".
    return "<unassigned>";
}

CsoundAudioProcessor::ChoiceParamSlot CsoundAudioProcessor::getChoiceParamSlot (int index) const
{
    jassert (index >= 0 && index < numChoiceParams);
    const juce::ScopedLock sl (choiceParamSlotsLock);
    return choiceParamSlots[(size_t) juce::jlimit (0, numChoiceParams - 1, index)];
}

void CsoundAudioProcessor::setChoiceParamSlot (int index, const ChoiceParamSlot& slot)
{
    jassert (index >= 0 && index < numChoiceParams);

    if (index < 0 || index >= numChoiceParams)
        return;

    {
        const juce::ScopedLock sl (choiceParamSlotsLock);
        choiceParamSlots[(size_t) index] = slot;
    }
    noteHostChannelName (slot.channelName);

    updateHostDisplay (juce::AudioProcessor::ChangeDetails().withParameterInfoChanged (true));
}

double CsoundAudioProcessor::denormalizeChannelParam (const ChannelParamSlot& slot, float normalized)
{
    normalized = juce::jlimit (0.0f, 1.0f, normalized);

    // Skew: stesso significato di juce::Slider::setSkewFactor (la stessa
    // convenzione usata da Cabbage per il campo skew di range()) - reshape
    // di x (0..1) PRIMA dell'interpolazione lineare tra min e max, con
    // x' = pow(x, 1/skew), NON pow(x, skew) (esponente invertito rispetto
    // a quanto scritto qui in precedenza: skew<1 deve dare PIU'
    // risoluzione vicino a MIN, skew>1 vicino a MAX - verificato contro il
    // comportamento di Cabbage, che segnalava lo skew letto "al contrario"
    // - es. 0.5 in Cabbage si comportava come se fosse 2, cioe' 1/0.5).
    // skew<=0 non ha senso (pow indefinito/instabile), ripieghiamo su 1
    // (lineare) in quel caso.
    const double skew = slot.skew > 0.0f ? (double) slot.skew : 1.0;
    const double shaped = ! juce::approximatelyEqual (skew, 1.0) ? std::pow ((double) normalized, 1.0 / skew)
                                                                   : (double) normalized;
    double real = juce::jmap (shaped, 0.0, 1.0, (double) slot.minValue, (double) slot.maxValue);

    // Increment: quantizza al multiplo piu' vicino a partire da minValue -
    // <= 0 disabilita lo snap (valore continuo, comportamento di prima).
    if (slot.increment > 0.0f)
    {
        const double steps = std::round ((real - (double) slot.minValue) / (double) slot.increment);
        real = (double) slot.minValue + steps * (double) slot.increment;
        real = juce::jlimit ((double) juce::jmin (slot.minValue, slot.maxValue),
                              (double) juce::jmax (slot.minValue, slot.maxValue), real);
    }

    return real;
}

float CsoundAudioProcessor::normalizeChannelParam (const ChannelParamSlot& slot, double real)
{
    if (juce::approximatelyEqual ((double) slot.maxValue, (double) slot.minValue))
        return 0.0f;

    // Inversa di denormalizeChannelParam: dal valore reale alla forma
    // "shaped" (0..1, interpolazione lineare tra min/max), poi inversa di
    // shaped = pow(x, 1/skew) => x = pow(shaped, skew).
    // Lo snap dell'increment non ha un'inversa esatta (e' una perdita di
    // informazione voluta): qui si normalizza il valore reale cosi' com'e'.
    const double shaped = juce::jlimit (0.0, 1.0, juce::jmap (real, (double) slot.minValue, (double) slot.maxValue, 0.0, 1.0));
    const double skew = slot.skew > 0.0f ? (double) slot.skew : 1.0;

    if (! juce::approximatelyEqual (skew, 1.0))
        return (float) juce::jlimit (0.0, 1.0, std::pow (shaped, skew));

    return (float) shaped;
}

// Sincronizzazione parametri <-> canali Csound, una volta per blocco (thread
// audio). Host -> Csound: il valore del parametro viene scritto nel canale
// solo quando cambia. Csound -> host (chnset): se il canale non contiene piu'
// l'ultimo valore scritto da qui, l'ha cambiato il codice Csound; il valore
// NON viene sovrascritto e viene passato al thread dei messaggi
// (applyChannelValuesFromCsound), che aggiorna il parametro: slider della
// UI, host e automazione lo vedono. Finche' il parametro non e' aggiornato
// il canale resta com'e' (syncHold).
// Prima di questa modifica il valore del parametro veniva riscritto nel
// canale a ogni blocco: un chnset su un canale mappato veniva cancellato
// subito e la UI non si muoveva mai.
template <typename ToNormalized>
void CsoundAudioProcessor::syncChannel (CSOUND* cs, int index, const juce::String& name,
                                        cs_float hostValue, ToNormalized toNormalized)
{
    int err = 0;
    const cs_float current = CsoundAPI::csoundGetControlChannel (cs, name.toRawUTF8(), &err);
    const bool readable = (err == CSOUND_SUCCESS);

    // Csound ha scritto il canale (chnset):
    //  - dopo l'ultimo valore scritto da qui, oppure
    //  - prima del primo blocco (codice globale / instr 0 in csoundStart:
    //    "chnset 0.5, \"Cutoff\"" fuori dagli strumenti). Un canale appena
    //    creato vale 0: un valore diverso da 0 e da quello dell'host e' una
    //    scrittura di Csound.
    const bool csoundWrote = readable
                          && (syncHasSent[(size_t) index] ? current != syncLastSent[(size_t) index]
                                                          : (current != 0 && current != hostValue));
    if (csoundWrote)
    {
        syncLastSent[(size_t) index] = current;
        syncHasSent[(size_t) index] = true;
        syncHold[(size_t) index] = true;
        syncFromCsound[(size_t) index].store (juce::jlimit (0.0f, 1.0f, toNormalized (current)));
        return;
    }

    if (syncHold[(size_t) index])
    {
        if (syncFromCsound[(size_t) index].load() >= 0.0f)
            return; // il thread dei messaggi non ha ancora aggiornato il parametro

        syncHold[(size_t) index] = false;
    }

    if (! syncHasSent[(size_t) index])
    {
        CsoundAPI::csoundSetControlChannel (cs, name.toRawUTF8(), hostValue);
        syncLastSent[(size_t) index] = hostValue;
        syncHasSent[(size_t) index] = true;
        return;
    }

    // Host cambiato? Confronto sui valori normalizzati: dopo un chnset il
    // parametro segue il valore di Csound, ma denormalizzarlo di nuovo puo'
    // dare un numero di pochissimo diverso (precisione float, step, skew).
    // Non e' un cambiamento dell'host e il canale non va riscritto,
    // altrimenti un chnset continuo e l'host si alternerebbero a ogni blocco.
    if (hostValue != syncLastSent[(size_t) index]
        && std::abs (toNormalized (hostValue) - toNormalized (syncLastSent[(size_t) index])) > 1.0e-5f)
    {
        CsoundAPI::csoundSetControlChannel (cs, name.toRawUTF8(), hostValue);
        syncLastSent[(size_t) index] = hostValue;
    }
}

void CsoundAudioProcessor::warnAudioChannelConflicts (const juce::String& csdText)
{
    // Nomi dei canali mappati sui parametri (tutti i tipi di slot).
    juce::StringArray names;
    {
        const juce::ScopedLock sl (channelParamSlotsLock);
        for (const auto& s : channelParamSlots) if (s.channelName.isNotEmpty()) names.addIfNotAlreadyThere (s.channelName);
    }
    {
        const juce::ScopedLock sl (intParamSlotsLock);
        for (const auto& s : intParamSlots) if (s.channelName.isNotEmpty()) names.addIfNotAlreadyThere (s.channelName);
    }
    {
        const juce::ScopedLock sl (boolParamSlotsLock);
        for (const auto& s : boolParamSlots) if (s.channelName.isNotEmpty()) names.addIfNotAlreadyThere (s.channelName);
    }
    {
        const juce::ScopedLock sl (choiceParamSlotsLock);
        for (const auto& s : choiceParamSlots) if (s.channelName.isNotEmpty()) names.addIfNotAlreadyThere (s.channelName);
    }

    if (names.isEmpty())
        return;

    // Solo l'orchestra, senza commenti (; // e /* */) e senza stringhe
    // diverse dai nomi cercati - basta togliere i commenti.
    auto code = csdText.fromFirstOccurrenceOf ("<CsInstruments>", false, false)
                       .upToFirstOccurrenceOf ("</CsInstruments>", false, false);
    if (code.isEmpty())
        code = csdText;

    // Commenti tolti con una scansione lineare (csoundNav::stripComments):
    // una regex "/\*[\s\S]*?\*/" su tutto il file, con std::regex di libc++
    // (macOS/iOS), puo' esaurire lo stack o lanciare regex_error su file
    // lunghi - e un'eccezione che esce da un plugin fa crollare l'host.
    juce::StringArray codeLines;
    codeLines.addLines (code);
    std::string src = csoundNav::stripComments (codeLines, true).joinIntoString ("\n").toStdString();

    auto escape = [] (const juce::String& n)
    {
        std::string out;
        for (auto c : n.toStdString())
        {
            if (std::strchr (R"(\^$.|?*+()[]{}-)", c) != nullptr)
                out += '\\';
            out += c;
        }
        return out;
    };

    try
    {
    for (const auto& name : names)
    {
        const auto q = "\"" + escape (name) + "\"";
        // Variabile audio: aXxx / gaXxx (sintassi classica) o xxx:a (Csound 7).
        const std::string avar = R"((?:\bg?a\w*|\b\w+:a)(?:\[\])*)";

        const std::regex patterns[] = {
            std::regex (avar + R"(\s*(?:=\s*)?chnget(?::a)?\s*\(?\s*)" + q),          // asig chnget "x" / asig = chnget("x")
            std::regex (R"(\bchnget:a\s*\(\s*)" + q),                                 // chnget:a("x")
            std::regex (R"(\bchn(?:set|mix)(?::a)?\s*\(?\s*)" + avar + R"(\s*,\s*)" + q), // chnset asig, "x"
            std::regex (R"(\bchn_a\s*\(?\s*)" + q),                                   // chn_a "x", ...
        };

        for (const auto& re : patterns)
        {
            if (std::regex_search (src, re))
            {
                handleMessage ("Warning: channel \"" + name + "\" is a parameter (control channel) "
                               "but the code uses it as an AUDIO channel. A Csound channel has one type: "
                               "the audio chnget/chnset will fail (\"channel already exists with an "
                               "incompatible type\"). Use a different name for the audio bus, or read the "
                               "parameter as k and convert it: a(chnget:k(\"" + name + "\")).");
                break;
            }
        }
    }
    }
    catch (const std::exception&) {}   // solo un avviso: mai un'eccezione verso l'host
}

void CsoundAudioProcessor::warnFixedChannelOpcodes (const juce::String& csdText, int numOutputs, int numInputs)
{
    auto code = csdText.fromFirstOccurrenceOf ("<CsInstruments>", false, false)
                       .upToFirstOccurrenceOf ("</CsInstruments>", false, false);
    if (code.isEmpty())
        code = csdText;

    // Commenti e stringhe tolti con una scansione lineare (vedi sopra,
    // warnAudioChannelConflicts): niente regex su tutto il file.
    juce::StringArray codeLines;
    codeLines.addLines (code);
    std::string src = csoundNav::stripComments (codeLines, false).joinIntoString ("\n").toStdString();

    struct Fixed { const char* name; int channels; bool isInput; };
    static const Fixed fixedOpcodes[] = {
        { "out", 1, false }, { "outs", 2, false }, { "outq", 4, false }, { "outh", 6, false }, { "outo", 8, false }, { "outx", 16, false },
        { "in", 1, true },   { "ins", 2, true },   { "inq", 4, true },   { "inh", 6, true },   { "ino", 8, true },   { "inx", 16, true },
    };

    juce::StringArray found;
    try
    {
    for (const auto& op : fixedOpcodes)
    {
        const int hostChannels = op.isInput ? numInputs : numOutputs;
        if (hostChannels == op.channels)
            continue; // combacia: nessun problema

        // Opcode come parola a se' (non "outch", "outleta", "inch", "ins2"...),
        // in sintassi classica ("outs a1, a2") o funzionale ("outs(a1, a2)").
        const std::regex re ("(^|[^\\w:])" + std::string (op.name) + R"((?![\w:]))");
        if (std::regex_search (src, re))
            found.add (juce::String (op.name) + " (" + juce::String (op.channels) + (op.channels == 1 ? " channel" : " channels") + ")");
    }
    }
    catch (const std::exception&) {}   // solo un avviso: mai un'eccezione verso l'host

    if (found.isEmpty())
        return;

    handleMessage ("Warning: the code uses " + found.joinIntoString (", ")
                   + " but the track has " + juce::String (numOutputs) + " output"
                   + (numOutputs == 1 ? "" : "s") + " / " + juce::String (numInputs) + " input"
                   + (numInputs == 1 ? "" : "s") + ". Fixed-width I/O opcodes fail on fewer channels and ignore the "
                   "extra ones: prefer outch 1, aL, 2, aR and inch 1 / inch 2, which work with any nchnls (see the Guide).");
}

void CsoundAudioProcessor::pushChannelParametersToCsound (CSOUND* cs)
{
    // Nuovo motore: tutti i canali vanno riscritti dall'host (vedi
    // engineGeneration nel .h: NON si confronta il puntatore).
    juce::ignoreUnused (cs);
    if (const auto gen = engineGeneration.load(); gen != syncEngineGeneration)
    {
        syncEngineGeneration = gen;
        syncHasSent.fill (false);
        syncHold.fill (false);
        for (auto& v : syncFromCsound)
            v.store (-1.0f);
    }

    int base = 0;

    {
        const juce::ScopedLock sl (channelParamSlotsLock);

        for (int i = 0; i < numChannelParams; ++i)
        {
            const auto& slot = channelParamSlots[(size_t) i];

            if (slot.channelName.isEmpty())
                continue;

            if (auto* rawValue = apvts.getRawParameterValue (getChannelParamID (i)))
                syncChannel (cs, base + i, slot.channelName,
                             (cs_float) denormalizeChannelParam (slot, rawValue->load()),
                             [&slot] (cs_float v) { return normalizeChannelParam (slot, (double) v); });
        }
    }
    base += numChannelParams;

    // Interi: apvts.getRawParameterValue() per un AudioParameterInt torna il
    // valore NATIVO 0..intHostRangeMax (non 0..1): va rinormalizzato a 0..1
    // e poi smontato nel range reale dello slot (come IntHostParameter::getText).
    {
        const juce::ScopedLock sl (intParamSlotsLock);

        for (int i = 0; i < numIntParams; ++i)
        {
            const auto& slot = intParamSlots[(size_t) i];

            if (slot.channelName.isEmpty())
                continue;

            if (auto* rawValue = apvts.getRawParameterValue (getIntParamID (i)))
            {
                const float normalized = rawValue->load() / (float) intHostRangeMax;
                syncChannel (cs, base + i, slot.channelName,
                             (cs_float) denormalizeIntParam (slot, normalized),
                             [&slot] (cs_float v) { return normalizeIntParam (slot, (double) v); });
            }
        }
    }
    base += numIntParams;

    // Booleani: 0.0/1.0 diretto.
    {
        const juce::ScopedLock sl (boolParamSlotsLock);

        for (int i = 0; i < numBoolParams; ++i)
        {
            const auto& slot = boolParamSlots[(size_t) i];

            if (slot.channelName.isEmpty())
                continue;

            if (auto* rawValue = apvts.getRawParameterValue (getBoolParamID (i)))
                syncChannel (cs, base + i, slot.channelName, (cs_float) rawValue->load(),
                             [] (cs_float v) { return v != 0 ? 1.0f : 0.0f; });
        }
    }
    base += numBoolParams;

    // Scelta multipla: getRawParameterValue() di un AudioParameterChoice e'
    // gia' l'INDICE (0..maxChoiceOptions-1). Nel canale va indice + 1, come
    // in Cabbage (opzioni numerate da 1, vedi importCabbageParameters): un
    // .csd scritto per Cabbage confronta il canale con 1..N.
    {
        const juce::ScopedLock sl (choiceParamSlotsLock);

        for (int i = 0; i < numChoiceParams; ++i)
        {
            const auto& slot = choiceParamSlots[(size_t) i];

            if (slot.channelName.isEmpty())
                continue;

            if (auto* rawValue = apvts.getRawParameterValue (getChoiceParamID (i)))
            {
                const int optionIndex = juce::jlimit (0, maxChoiceOptions - 1, juce::roundToInt (rawValue->load()));
                syncChannel (cs, base + i, slot.channelName, (cs_float) (optionIndex + 1),
                             [] (cs_float v)
                             {
                                 const int index = juce::jlimit (0, maxChoiceOptions - 1, (int) std::lround ((double) v) - 1);
                                 return (float) index / (float) (maxChoiceOptions - 1);
                             });
            }
        }
    }
}

// Thread dei messaggi (timerCallback): valori scritti da Csound con chnset
// -> parametri (UI, host, automazione).
void CsoundAudioProcessor::applyChannelValuesFromCsound()
{
    for (int index = 0; index < numSyncSlots; ++index)
    {
        const float normalized = syncFromCsound[(size_t) index].load();
        if (normalized < 0.0f)
            continue;

        juce::String id;
        if (index < numChannelParams)                                        id = getChannelParamID (index);
        else if (index < numChannelParams + numIntParams)                    id = getIntParamID (index - numChannelParams);
        else if (index < numChannelParams + numIntParams + numBoolParams)    id = getBoolParamID (index - numChannelParams - numIntParams);
        else                                                                 id = getChoiceParamID (index - numChannelParams - numIntParams - numBoolParams);

        if (auto* param = apvts.getParameter (id))
            if (! juce::approximatelyEqual (param->getValue(), normalized))
                param->setValueNotifyingHost (normalized);

        // Solo se nel frattempo Csound non ha scritto un valore piu' nuovo.
        auto expected = normalized;
        syncFromCsound[(size_t) index].compare_exchange_strong (expected, -1.0f);
    }
}

//==============================================================================
const juce::String CsoundAudioProcessor::getName() const
{
    return JucePlugin_Name;
}

void CsoundAudioProcessor::prepareToPlay (double sampleRate, int samplesPerBlock)
{
    hostSampleRate = sampleRate;
    hostBlockSize  = samplesPerBlock;
    rebuildHostChannelMaps();

    // Capacita' riservate qui, fuori dal thread audio (vedi il commento su
    // incomingMidiQueue in PluginProcessor.h).
    incomingMidiQueue.ensureStorageAllocated (kMidiQueueCapacity);
    outgoingMidi.ensureSize (kMidiOutBufferBytes);

    // Se il motore e' gia' attivo (es. l'host richiama prepareToPlay per un
    // cambio di sample rate/buffer size mentre il plugin sta suonando) lo
    // lasciamo cosi' com'e': ricompilare qui causerebbe un glitch udibile a
    // meta' esecuzione.
    //
    // Se invece non e' attivo - sempre vero al primo caricamento, e anche
    // quando una DAW ricarica un progetto salvato - lo avviamo da solo con
    // l'ultimo codice conosciuto, cosi' il plugin suona di nuovo senza dover
    // premere "RUN" a mano ad ogni reload del progetto.
    //
    // pendingStateRestore e' vero se setStateInformation ha ripristinato il
    // .csd salvato PRIMA che arrivasse questa prepareToPlay (l'ordine tra le
    // due chiamate dipende dall'host, non e' garantito): in tal caso va
    // ricompilato anche se per qualche motivo il motore risultasse gia'
    // attivo, perche' altrimenti suonerebbe ancora il .csd di default.
    // Cambio del numero di canali della traccia (la DAW richiama
    // prepareToPlay dopo aver cambiato il layout dei bus): Csound va
    // ricompilato con il nuovo nchnls/nchnls_i, vedi compileAndStart.
    const bool channelsChanged = isEngineRunning()
                              && (compiledHostOutputs != juce::jmax (1, getMainBusNumOutputChannels())
                                  || compiledHostInputs != getMainBusNumInputChannels());

    // Csound gira alla sample rate dell'host (--sample-rate in
    // compileAndStart): se cambia va ricompilato. La dimensione del blocco
    // invece non conta (processBlock spezza il buffer in cicli di ksmps).
    const bool sampleRateChanged = isEngineRunning() && compiledSampleRate != sampleRate;

    if (pendingStateRestore.exchange (false) || ! isEngineRunning() || channelsChanged || sampleRateChanged)
    {
        // AUv3 (AUM e altri host iOS): JuceAudioUnitv3::init e
        // allocateRenderResources chiamano prepareToPlay su una coda XPC,
        // non sul message thread. compileAndStart deve girare sul message
        // thread: la compilazione si rimanda li'. Fino ad allora processBlock
        // suona silenzio (motore non attivo). Una sola compilazione in coda:
        // usa il testo e la sample rate correnti quando parte.
        if (! juce::MessageManager::getInstance()->isThisTheMessageThread())
        {
            if (! prepareCompileQueued.exchange (true))
            {
                juce::MessageManager::callAsync ([this, alive = aliveFlag]
                {
                    if (alive->load())
                        startEngineFromPrepare();
                });
            }
            return;
        }

        startEngineFromPrepare();
    }
}

void CsoundAudioProcessor::startEngineFromPrepare()
{
    jassert (juce::MessageManager::getInstance()->isThisTheMessageThread());

    prepareCompileQueued = false;
    pendingStateRestore  = false;   // compila gia' il testo ripristinato (getCsdText)

    {
        compileAndStart (getCsdText());

        // Standalone: al lancio dell'app il motore e' compilato e pronto ma
        // in pausa (Play o Apply per partire). Solo la prima volta: Apply,
        // Load e i riavvii successivi suonano subito come sempre.
        if (wrapperType == wrapperType_Standalone && ! standaloneLaunchHandled && isEngineRunning())
        {
            csoundPaused.store (true);
            handleMessage ("--- Csound is paused: press Play (or Apply) to start ---");
        }
        standaloneLaunchHandled = true;
    }
}

void CsoundAudioProcessor::releaseResources()
{
    // Standalone: il motore NON si distrugge qui. Lo standalone ferma e
    // riavvia il dispositivo audio da solo (all'avvio, quando macOS
    // riconfigura il dispositivo, cambiando dispositivo o buffer nelle
    // impostazioni): prima ogni volta Csound ripartiva da zero ("suona, si
    // interrompe e ricomincia"). Ora la performance riprende da dove era;
    // prepareToPlay ricompila solo se cambiano sample rate o canali. Il
    // motore si distrugge con il processor (vedi il distruttore).
    // Plug-in: come prima. Le DAW chiamano releaseResources/prepareToPlay
    // anche per un bounce offline, che deve ripartire da capo.
    if (wrapperType != wrapperType_Standalone)
        stopEngine();
}

bool CsoundAudioProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    // Da 1 a kMaxBusChannels canali in uscita (qualunque set: mono, stereo,
    // quad, 5.1, discreti...); ingresso disattivato o 1..kMaxBusChannels,
    // anche diverso dall'uscita: Csound ha nchnls e nchnls_i separati e
    // processBlock copia spin/spout canale per canale.
    const auto outSet = layouts.getMainOutputChannelSet();
    const auto inSet  = layouts.getMainInputChannelSet();

    if (outSet.isDisabled() || outSet.size() > kMaxBusChannels)
        return false;

    if (! inSet.isDisabled() && inSet.size() > kMaxBusChannels)
        return false;

    return true;
}

void CsoundAudioProcessor::buildPhysicalOrderMap (const juce::AudioChannelSet& set, std::array<int, kMaxBusChannels>& map)
{
    using CT = juce::AudioChannelSet::ChannelType;

    // Posizione (bit) di ciascun tipo di canale nello speaker arrangement
    // VST3 (Steinberg::Vst::Speaker): e' l'ordine fisico con cui l'host
    // consegna i canali. Stessa convenzione di JUCE (juce_VST3_Common.h):
    // leftSurroundRear/rightSurroundRear usano i bit di Ls/Rs quando il
    // layout non ha leftSurround/rightSurround (e' il caso del 7.1 di JUCE).
    auto vst3Bit = [] (CT t) -> int
    {
        switch (t)
        {
            case CT::left:               return 0;
            case CT::right:              return 1;
            case CT::centre:             return 2;
            case CT::LFE:                return 3;
            case CT::leftSurround:       return 4;
            case CT::rightSurround:      return 5;
            case CT::leftCentre:         return 6;
            case CT::rightCentre:        return 7;
            case CT::centreSurround:     return 8;
            case CT::leftSurroundSide:   return 9;
            case CT::rightSurroundSide:  return 10;
            case CT::topMiddle:          return 11;
            case CT::topFrontLeft:       return 12;
            case CT::topFrontCentre:     return 13;
            case CT::topFrontRight:      return 14;
            case CT::topRearLeft:        return 15;
            case CT::topRearCentre:      return 16;
            case CT::topRearRight:       return 17;
            case CT::LFE2:               return 18;
            case CT::leftSurroundRear:   return 4;
            case CT::rightSurroundRear:  return 5;
            case CT::wideLeft:           return 19;
            case CT::wideRight:          return 20;
            default:                     return -1; // discreti, ambisonics, altro: identita'
        }
    };

    const int n = juce::jmin (kMaxBusChannels, set.size());

    for (int i = 0; i < kMaxBusChannels; ++i)
        map[(size_t) i] = i;

    // (bit, indice JUCE) ordinati per bit = ordine fisico.
    std::vector<std::pair<int, int>> order;

    for (int i = 0; i < n; ++i)
    {
        const int bit = vst3Bit (set.getTypeOfChannel (i));

        if (bit < 0)
            return; // layout non "con nome": ordine JUCE = ordine fisico

        order.emplace_back (bit, i);
    }

    std::sort (order.begin(), order.end());

    for (int physical = 0; physical < (int) order.size(); ++physical)
        map[(size_t) physical] = order[(size_t) physical].second;
}

void CsoundAudioProcessor::rebuildHostChannelMaps()
{
    buildPhysicalOrderMap (getChannelLayoutOfBus (false, 0), hostOutputIndex);
    buildPhysicalOrderMap (getChannelLayoutOfBus (true, 0),  hostInputIndex);
}

void CsoundAudioProcessor::setFollowCsdChannels (bool shouldFollow)
{
    if (followCsdChannels.exchange (shouldFollow) == shouldFollow)
        return;

    // Cambia il modo in cui si calcola nchnls: ricompila subito.
    if (juce::MessageManager::getInstance()->isThisTheMessageThread())
        compileAndStart (getCsdText());
}

int CsoundAudioProcessor::parseDeclaredHeaderValue (const juce::String& csdText, const juce::String& name)
{
    // "nchnls = 4" / "nchnls=4" a inizio riga (spazi a parte), fuori dai
    // commenti; prima occorrenza. Niente regex: una scansione riga per riga.
    juce::StringArray lines;
    lines.addLines (csdText);

    for (auto line : lines)
    {
        const int comment = line.indexOfChar (';');
        if (comment >= 0)
            line = line.substring (0, comment);

        line = line.trim();

        if (! line.startsWith (name))
            continue;

        auto rest = line.substring (name.length()).trimStart();

        if (! rest.startsWith ("="))
            continue;

        rest = rest.substring (1).trim();
        const int value = rest.getIntValue();

        if (value > 0 && rest.isNotEmpty() && juce::CharacterFunctions::isDigit (rest[0]))
            return value;
    }

    return 0;
}

//==============================================================================
void CsoundAudioProcessor::compileAndStart (const juce::String& newCsdText)
{
    jassert (juce::MessageManager::getInstance()->isThisTheMessageThread());

    // Apply (o qualunque ricompilazione) toglie la pausa: si riparte suonando.
    csoundPaused.store (false);
    clearLiveVariables();   // valori dal vivo: legati al motore che sta per sparire

    // CsoundAPI::load() aggancia i puntatori CsoundAPI::csoundXxx ai simboli
    // di Csound linkati STATICAMENTE (vedi CsoundDynamicLib.h): idempotente,
    // non puo' fallire, ma va chiamata prima di ogni altro uso. Il
    // controllo dell'esito resta per sicurezza: senza motore meglio fermarsi
    // qui con un messaggio chiaro in console che un crash piu' avanti.
    if (! CsoundAPI::isLoaded())
    {
        juce::String errorMessage;

        if (! CsoundAPI::load (&errorMessage))
        {
            handleMessage ("Error: " + errorMessage);
            return;
        }
    }

    // suspendProcessing() dice all'host/wrapper di non chiamare processBlock()
    // mentre sostituiamo il motore: e' la protezione minima per evitare che
    // il thread audio legga un CSOUND* appena distrutto. Per garanzie
    // real-time piu' rigorose (Fase 4+) l'istanza vecchia andrebbe passata
    // a una coda e distrutta dopo qualche ciclo, non subito qui.
    suspendProcessing (true);

    if (auto* old = activeCsound.exchange (nullptr))
    {
        ready = false;
        clearAudioPeakWatches();   // puntatori ai canali del motore che sta per sparire
        resetLiveCache();
        CsoundAPI::csoundReset (old);
        CsoundAPI::csoundDestroy (old);
    }

    // Accessi alle cartelle di Config del motore appena distrutto (iOS):
    // chiusi qui, riaperti sotto da openUserFolder per il nuovo motore.
    folderAccess.clear();

    setCsdText (newCsdText);

    // CsoundAPI::csoundInitialize() e' idempotente: e' sicuro chiamarla ogni volta che
    // creiamo una nuova istanza (mirror del pattern usato in csGrain).
    // NO_SIGNAL_HANDLER: un plugin non deve installare gestori di segnale
    // nel processo dell'host (Csound chiamerebbe exit(1) e chiuderebbe
    // l'host o l'estensione AUv3 con tutte le istanze).
    CsoundAPI::csoundInitialize (CSOUNDINIT_NO_SIGNAL_HANDLER | CSOUNDINIT_NO_ATEXIT);

    // Il secondo argomento di CsoundAPI::csoundCreate() (opcodedir) sovrascrive la
    // cartella di default - assoluta e quindi inutilizzabile in un bundle
    // distribuito - da cui Csound carica gli opcode plugin extra. Vedi
    // getEmbeddedOpcodeDir() piu' sopra.
    const auto opcodeDir = getEmbeddedOpcodeDir();
    auto* cs = CsoundAPI::csoundCreate (nullptr, opcodeDir.isNotEmpty() ? opcodeDir.toRawUTF8() : nullptr);

    if (cs == nullptr)
    {
        handleMessage ("Error: could not create the Csound instance.");
        suspendProcessing (false);
        return;
    }

    CsoundAPI::csoundSetHostData (cs, this);
    CsoundAPI::csoundSetMessageCallback (cs, messageCallback);

   #if APECSOUND_WITH_OSC
    // Opcode OSC (OSCinit, OSClisten, OSCsend...): compilati staticamente in
    // libcsoundosc.a (vedi build_csound_static_macos.sh, sezione 3b), Csound
    // non puo' caricarli come plugin. Vanno registrati su ogni nuova istanza.
    if (apecsound_register_osc_opcodes (cs) != 0)
        handleMessage ("Warning: OSC opcodes could not be registered.");
   #endif

    // Grafici (ftable, display, dispfft...) -> pannello "Graphs" del menu
    // principale. Senza callback dell'host Csound stamperebbe i grafici come
    // testo ASCII nella console (con --displays), intasandola fino a bloccare
    // la DAW. I display vengono poi attivati SEMPRE (dopo la compilazione,
    // vedi sotto), qualunque -d contengano le <CsOptions>.
    graphStore.clear();
    ftableChecksums.clear();
    ::csoundSetIsGraphable (cs, 1);
    ::csoundSetMakeGraphCallback (cs, makeGraphCallback);
    ::csoundSetDrawGraphCallback (cs, drawGraphCallback);
    ::csoundSetKillGraphCallback (cs, killGraphCallback);

    // Dice a Csound che l'I/O audio e' gestito dall'host (noi, tramite
    // processBlock/spin/spout), non da un device che Csound apre da solo.
    // In Csound 7 questa funzione non prende piu' argomenti extra.
    CsoundAPI::csoundSetHostAudioIO (cs);

    // Idem per il MIDI: i 6 callback sotto collegano i messaggi che arrivano/
    // partono da processBlock() (host o wrapper Standalone) al motore Csound,
    // che li legge/scrive con gli opcode midiin/midiout standard.
    CsoundAPI::csoundSetHostMIDIIO (cs);
    CsoundAPI::csoundSetExternalMidiInOpenCallback   (cs, midiInOpenCallback);
    CsoundAPI::csoundSetExternalMidiReadCallback     (cs, midiInReadCallback);
    CsoundAPI::csoundSetExternalMidiInCloseCallback  (cs, midiInCloseCallback);
    CsoundAPI::csoundSetExternalMidiOutOpenCallback  (cs, midiOutOpenCallback);
    CsoundAPI::csoundSetExternalMidiWriteCallback    (cs, midiOutWriteCallback);
    CsoundAPI::csoundSetExternalMidiOutCloseCallback (cs, midiOutCloseCallback);

    incomingMidiQueue.clearQuick();
    outgoingMidiBuffer = nullptr;

    CsoundAPI::csoundSetOption (cs, "-+rtaudio=null");
    CsoundAPI::csoundSetOption (cs, "-+rtmidi=null");

    // -M0/-Q0 sono quello che davvero "attiva" il motore MIDI realtime di
    // Csound: senza, Csound non chiama MAI midiInOpenCallback/
    // midiOutOpenCallback (i callback da soli, con -+rtmidi=null, non
    // bastano - servono solo a dirgli di non usare un device reale, ma e'
    // -M/-Q a dirgli che un ingresso/uscita MIDI esiste e va aperto). Il
    // numero dopo -M/-Q e' ignorato quando l'I/O e' host-implemented: viene
    // comunque instradato ai nostri 6 callback esterni.
    CsoundAPI::csoundSetOption (cs, "-M0");
    CsoundAPI::csoundSetOption (cs, "-Q0");

    CsoundAPI::csoundSetOption (cs, "-d");            // niente finestre di display/grafici
    CsoundAPI::csoundSetOption (cs, "-+msg_color=0"); // niente codici colore ANSI nei messaggi (rovinerebbero la console)

    // Cartelle di Csound (vedi getCsoundFolder e le chiavi k...FolderKey):
    //   SSDIR  (file audio da leggere)    cartella del .csd + apeCsound/SSDIR,  += extra da Config
    //   SADIR  (file di analisi)          cartella del .csd + apeCsound/SADIR,  += extra da Config
    //   INCDIR (#include)                 cartella del .csd + apeCsound/INCDIR, += extra da Config
    //   SFDIR  (file audio scritti)       Output Files Folder da Config, altrimenti apeCsound/SFDIR
    // SFDIR non usa "+=": Csound scrive sempre nella PRIMA cartella della
    // lista (la consulta anche in lettura, dopo SSDIR). Le cartelle extra
    // (solo desktop) vanno in coda con "+=". Un "--env:..." in <CsOptions>
    // viene letto DOPO e quindi prevale. Valori tra virgolette:
    // csoundSetOption separa le opzioni sugli spazi.
    // Cartella del .csd per il codice (canali stringa CSD_DIR e CSD_PATH,
    // quest'ultimo come in Cabbage), impostati dopo la compilazione e prima
    // di csoundStart: il codice globale e l'instr 0 (eseguiti in
    // csoundStart) li leggono gia'.
    // Senza file collegato: la cartella dei file scritti (SFDIR), mai vuota,
    // cosi' un percorso costruito con sprintf non finisce nella radice.
    juce::String csdDirForCode;
    {
        const auto linked = getLinkedCsdFile();
        const auto csdFolder = linked.existsAsFile() ? linked.getParentDirectory() : juce::File{};

        auto setSearchPath = [this, cs, &csdFolder] (const char* envName, const char* extraKey)
        {
            juce::StringArray dirs;

            if (csdFolder != juce::File{})
                dirs.add (csdFolder.getFullPathName());

            const auto fixed = getCsoundFolder (envName);

            if (fixed.isDirectory())
                dirs.addIfNotAlreadyThere (fixed.getFullPathName());

            if (! dirs.isEmpty())
                CsoundAPI::csoundSetOption (cs, ("--env:" + juce::String (envName) + "=\"" + dirs.joinIntoString (";") + "\"").toRawUTF8());

            const auto extra = openUserFolder (extraKey);

            if (extra != juce::File{} && ! dirs.contains (extra.getFullPathName()))
                CsoundAPI::csoundSetOption (cs, ("--env:" + juce::String (envName) + "+=\"" + extra.getFullPathName() + "\"").toRawUTF8());
        };

        setSearchPath ("SSDIR",  kExtraSamplesFolderKey);
        setSearchPath ("SADIR",  kExtraAnalysisFolderKey);
        setSearchPath ("INCDIR", kExtraIncludeFolderKey);

        const auto outputFolder = openUserFolder (kOutputFilesFolderKey);

        const auto writeFolder = outputFolder != juce::File{} ? outputFolder : getOutputFilesFolder();

        if (writeFolder.isDirectory())
            CsoundAPI::csoundSetOption (cs, ("--env:SFDIR=\"" + writeFolder.getFullPathName() + "\"").toRawUTF8());

        csdDirForCode = csdFolder != juce::File{} ? csdFolder.getFullPathName() : writeFolder.getFullPathName();
    }
    auto setCsdDirChannels = [cs, &csdDirForCode]
    {
        if (CsoundAPI::csoundSetStringChannel == nullptr)
            return;
        for (const char* name : { "CSD_DIR", "CSD_PATH" })
            CsoundAPI::csoundSetStringChannel (cs, name, csdDirForCode.toRawUTF8());
    };

    // Forziamo sr e ksmps a coincidere con host sample rate e block size:
    // cosi' non serve resampling e il ciclo in processBlock() e' quasi
    // sempre un singolo passaggio. Il .csd puo' comunque dichiarare valori
    // diversi in <CsInstruments>: qui li sovrascriviamo deliberatamente.
    CsoundAPI::csoundSetOption (cs, ("--sample-rate=" + juce::String (hostSampleRate, 0)).toRawUTF8());
    //CsoundAPI::csoundSetOption (cs, ("--ksmps=" + juce::String (hostBlockSize)).toRawUTF8());
    // Canali: vedi setFollowCsdChannels in PluginProcessor.h.
    const int hostOut = juce::jmax (1, getMainBusNumOutputChannels());
    const int hostIn  = getMainBusNumInputChannels();
    const int csdOut  = parseDeclaredHeaderValue (newCsdText, "nchnls");
    const int csdIn   = parseDeclaredHeaderValue (newCsdText, "nchnls_i");
    compiledHostOutputs = hostOut;
    compiledHostInputs  = hostIn;
    compiledSampleRate  = hostSampleRate;
    rebuildHostChannelMaps();

    // Valori dalla traccia (usati quando non si segue il .csd o quando il
    // .csd non li dichiara). Min 2 in uscita: "outs" con nchnls = 1 e' un
    // errore di init in Csound, e quasi tutti i .csd lo usano; su una
    // traccia mono processBlock prende il solo canale sinistro.
    const int trackOut = juce::jmax (2, hostOut);
    const int trackIn  = hostIn;
    const bool follow  = followCsdChannels.load();

    const int csOut = follow && csdOut > 0 ? csdOut : trackOut;
    const int csIn  = follow && csdIn  > 0 ? csdIn  : trackIn;

    CsoundAPI::csoundSetOption (cs, ("--nchnls=" + juce::String (csOut)).toRawUTF8());

    if (csIn > 0)
        CsoundAPI::csoundSetOption (cs, ("--nchnls_i=" + juce::String (csIn)).toRawUTF8());

    if (follow)
    {
        if (csdOut > 0 && csdOut != hostOut)
            handleMessage ("Channels: nchnls = " + juce::String (csdOut) + " from the CSD, the track has "
                           + juce::String (hostOut) + " output channel(s): extra channels on either side are silent"
                           " (disable Config > \"Follow CSD nchnls\" to let Csound follow the track).");

        if (csdOut == 0)
            handleMessage ("Channels: the CSD does not declare nchnls, using the track: nchnls = " + juce::String (csOut) + ".");

        if (csdIn > 0 && csdIn != hostIn)
            handleMessage ("Channels: nchnls_i = " + juce::String (csdIn) + " from the CSD, the track has "
                           + juce::String (hostIn) + " input channel(s).");
    }
    else
    {
        if (csdOut > 0 && csdOut != csOut)
            handleMessage ("Channels: the CSD declares nchnls = " + juce::String (csdOut)
                           + ", the track has " + juce::String (hostOut) + " output channel(s): Csound runs with nchnls = "
                           + juce::String (csOut) + " (enable Config > \"Follow CSD nchnls\" to keep the CSD value).");

        if (csdIn > 0 && hostIn > 0 && csdIn != hostIn)
            handleMessage ("Channels: the CSD declares nchnls_i = " + juce::String (csdIn)
                           + ", the track has " + juce::String (hostIn) + " input channel(s): Csound runs with nchnls_i = "
                           + juce::String (hostIn) + ".");
    }
    
    // csoundCompileCsdText non esiste piu' in Csound 7: csoundCompileCSD
    // con mode=1 fa lo stesso lavoro (il secondo argomento e' codice CSD
    // testuale, non un path di file), async=0 perche' qui csoundStart viene
    // chiamata DOPO (vedi la doc di csoundCompileCSD in csound.h: in questo
    // ordine <CsOptions>/<CsScore> vengono preprocessati normalmente).
    // Errori con riga: si raccolgono i messaggi di compilazione e avvio
    // (anche quelli dell'instr 0 in csoundStart) e si analizzano all'uscita
    // da questa funzione, qualunque sia il punto di uscita.
    codeDiagnostics.clear();
    compileOutput.clear();
    capturingCompileOutput = true;

    struct DiagnosticsScope
    {
        CsoundAudioProcessor& owner;
        ~DiagnosticsScope() { owner.finishCompileDiagnostics(); }
    } diagnosticsScope { *this };

    const int compileResult = CsoundAPI::csoundCompileCSD (cs, newCsdText.toRawUTF8(), 1, 0);

    if (compileResult != CSOUND_SUCCESS)
    {
        handleMessage ("Compilation failed (code " + juce::String (compileResult) + "). Check the console for details.");
        CsoundAPI::csoundDestroy (cs);
        suspendProcessing (false);
        return;
    }

    // Display sempre attivi per il pannello "Graphs", anche con -d nelle
    // <CsOptions> (molto comune: "-odac -d"). csoundSetOption non e' piu'
    // accettata dopo la compilazione, ma i display vengono inizializzati
    // solo in csoundStart (csoundInitDisplay): si scrive il flag direttamente
    // nelle opzioni del motore (csoundGetParams restituisce quelle vive).
    if (auto* params = const_cast<OPARMS*> (::csoundGetParams (cs)))
        params->displays = 1;

    setCsdDirChannels();

    if (CsoundAPI::csoundStart (cs) != CSOUND_SUCCESS)
    {
        handleMessage ("Could not start the Csound engine.");
        CsoundAPI::csoundDestroy (cs);
        suspendProcessing (false);
        return;
    }

    warnAudioChannelConflicts (newCsdText);

    // csoundGetNchnls/csoundGetNchnlsInput non esistono piu': un'unica
    // CsoundAPI::csoundGetChannels(cs, isInput) le sostituisce entrambe.
    csKsmps            = CsoundAPI::csoundGetKsmps (cs);
    liveListenBuffer.assign ((size_t) juce::jmax (1, csKsmps), (cs_float) 0);   // Listen (processing sospeso qui)
    csNumChannels      = (int) CsoundAPI::csoundGetChannels (cs, 0);
    csInputChannels    = (int) CsoundAPI::csoundGetChannels (cs, 1);
    warnFixedChannelOpcodes (newCsdText, csNumChannels, csInputChannels);
    {
        const double zeroDbfs = (double) ::csoundGet0dBFS (cs);
        csInScale  = (float) (zeroDbfs > 0 ? zeroDbfs : 1.0);
        csOutScale = (float) (zeroDbfs > 0 ? 1.0 / zeroDbfs : 1.0);
    }
    ksmpsPos           = 0;

    if (csKsmps <= 0 || csNumChannels <= 0)
    {
        handleMessage ("Invalid audio configuration (ksmps/nchnls). Check <CsInstruments>.");
        CsoundAPI::csoundDestroy (cs);
        suspendProcessing (false);
        return;
    }

    // spout appena allocato da Csound e' a zero (in Csound 7 e' const per
    // l'host): il primo tick restituisce silenzio mentre spin si riempie,
    // quindi l'output e' in ritardo di esattamente csKsmps campioni.
    setLatencySamples (csKsmps);

    // A) latenza introdotta dal plugin, sempre in console a ogni Apply.
    // B) avviso se ksmps e' alto: la latenza pesa sul monitoraggio live.
    {
        const double sr = hostSampleRate > 0.0 ? hostSampleRate : 44100.0;
        const double latencyMs = 1000.0 * (double) csKsmps / sr;
        const auto msText = juce::String (latencyMs, 2) + " ms @ "
                          + juce::String (sr / 1000.0, 1) + " kHz";

        handleMessage ("Latency: " + juce::String (csKsmps) + " samples ("
                       + msText + ", compensated by the host)");
        handleMessage ("Channels: nchnls = " + juce::String (csNumChannels) + ", nchnls_i = " + juce::String (csInputChannels)
                       + " (track: " + juce::String (compiledHostOutputs) + " out, " + juce::String (compiledHostInputs) + " in, layout "
                       + getChannelLayoutOfBus (false, 0).getDescription() + ")");

        // Layout surround: mostra la corrispondenza canale fisico -> canale
        // JUCE se non e' l'identita' (per capire dove finisce "outch n").
        juce::String remap;
        for (int i = 0; i < juce::jmin (kMaxBusChannels, compiledHostOutputs); ++i)
            if (hostOutputIndex[(size_t) i] != i)
                remap << (remap.isEmpty() ? "" : ", ") << "outch " << (i + 1) << " -> buffer " << (hostOutputIndex[(size_t) i] + 1);

        if (remap.isNotEmpty())
            handleMessage ("Channels: surround layout reordered by the host wrapper, compensated: " + remap);

        if (csKsmps > kHighKsmpsWarningThreshold)
            handleMessage ("Warning: ksmps " + juce::String (csKsmps) + " adds "
                           + msText + " latency on live input."
                           " Use a lower ksmps (16-64) for live monitoring.");
    }

    // Canali del trasporto host risolti/creati QUI (thread dei messaggi,
    // prima che il motore sia visibile al ciclo audio): nessuna allocazione
    // nel primo processBlock().
    resolveHostTransportChannels (cs);

    engineGeneration.fetch_add (1);
    engineFinishedPending.store (false);
    {
        // Motore nuovo: nessun canale "avanzato" dalla battitura dei nomi.
        const juce::ScopedLock sl (hostTouchedChannelsLock);
        hostTouchedChannels.clear();
    }   // nessuno "stop" in ritardo del motore precedente
    activeCsound.store (cs);
    ready = true;

    suspendProcessing (false);

    // Motore nuovo: lo strumento delle righe EVENT va ricompilato.
    slotEventsSignature.clear();
    slotEventsDirty = true;
    slotEventsChangedAt = 0;

    listeners.call ([] (Listener& l) { l.csoundEngineStarted(); });
}

void CsoundAudioProcessor::stopEngine()
{
    suspendProcessing (true);

    if (auto* old = activeCsound.exchange (nullptr))
    {
        ready = false;
        clearAudioPeakWatches();
        resetLiveCache();
        CsoundAPI::csoundReset (old);
        CsoundAPI::csoundDestroy (old);

        incomingMidiQueue.clearQuick();
        outgoingMidiBuffer = nullptr;

        suspendProcessing (false);
        listeners.call ([] (Listener& l) { l.csoundEngineStopped(); });
        return;
    }

    suspendProcessing (false);
}

//==============================================================================
void CsoundAudioProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages)
{
    juce::ScopedNoDenormals noDenormals;

    auto* cs = activeCsound.load();
    const int numIn       = getTotalNumInputChannels();
    const int numOut      = getTotalNumOutputChannels();
    const int numSamples  = buffer.getNumSamples();

    if (cs == nullptr || ! ready.load())
    {
        buffer.clear();
        midiMessages.clear();
        return;
    }

    // Pausa: la performance e' sospesa, non bypassata - Csound non viene
    // eseguito e l'uscita e' silenzio (niente ingresso che passa, niente
    // MIDI verso l'host). Il motore riprende esattamente da dove era.
    if (csoundPaused.load())
    {
        buffer.clear();
        midiMessages.clear();
        return;
    }

    // Una volta per blocco (non per ogni tick a ksmps: la UI/automazione
    // host non cambia cosi' in fretta da servire piu' di cosi') spinge i
    // 64 "macro" parametri (float/int/bool/choice) verso i canali Csound a
    // cui sono assegnati.
    pushChannelParametersToCsound (cs);
    pushHostTransportToCsound (cs);

    // Tastiera virtuale (menu > Show Keyboard): le sue note entrano qui, nel
    // MIDI del blocco, come se arrivassero dall'host; le note dell'host
    // aggiornano a loro volta i tasti illuminati. Solo mentre Csound suona
    // (in pausa o a motore fermo si esce prima). Non tocca i device MIDI e
    // non esce verso l'host: midiMessages viene sostituito piu' sotto con
    // il MIDI generato da Csound.
    virtualKeyboardState.processNextMidiBuffer (midiMessages, 0, numSamples, true);

    // Messaggi MIDI in ingresso di questo blocco: midiInReadCallback li
    // consuma durante CsoundAPI::csoundPerformKsmps() qui sotto (stesso thread audio).
    incomingMidiQueue.clearQuick();

    for (const auto metadata : midiMessages)
    {
        if (incomingMidiQueue.size() >= kMidiQueueCapacity)
            break;   // oltre la capacita' riservata: scartati (mai allocare qui)
        incomingMidiQueue.add (metadata.getMessage());
    }

    // I messaggi MIDI generati da Csound in questo blocco (es. midiout)
    // finiscono in outgoingMidi (membro preallocato) tramite
    // midiOutWriteCallback; alla fine rimpiazzano il contenuto di
    // midiMessages, come e' convenzione in JUCE per i plugin che producono
    // MIDI. swapWith scambia le memorie: entrambe restano allocate.
    outgoingMidi.clear();
    outgoingMidiBuffer = &outgoingMidi;

    int written = 0;

    while (written < numSamples)
    {
        // Quanti campioni mancano per completare il tick corrente.
        const int frames = juce::jmin (csKsmps - ksmpsPos, numSamples - written);

        cs_float*       spin  = CsoundAPI::csoundGetSpin  (cs);
        const cs_float* spout = CsoundAPI::csoundGetSpout (cs);

        // 1) Input host -> spin, alla stessa posizione del tick. Va fatto
        //    PRIMA di scrivere l'output: in JUCE il buffer e' in-place, i
        //    canali di uscita sovrascrivono quelli di ingresso.
        for (int ch = 0; ch < csInputChannels; ++ch)
        {
            // Canali Csound oltre quelli dell'host: silenzio (non la copia
            // dell'ultimo canale host). hostInputIndex: ordine fisico della
            // traccia -> indice del buffer JUCE (vedi rebuildHostChannelMaps).
            const int hostCh = ch < numIn && ch < kMaxBusChannels ? hostInputIndex[(size_t) ch] : -1;
            const float* src = hostCh >= 0 && hostCh < numIn ? buffer.getReadPointer (hostCh, written) : nullptr;

            for (int i = 0; i < frames; ++i)
                spin[(size_t) (ksmpsPos + i) * (size_t) csInputChannels + (size_t) ch] = src != nullptr ? (cs_float) (src[i] * csInScale) : (cs_float) 0;
        }

        // 2) spout (calcolato al tick precedente) -> output host.
        for (int ch = 0; ch < numOut; ++ch)
        {
            // ch = canale FISICO della traccia (1 = "outch 1"); hostCh =
            // dove sta nel buffer JUCE (vedi rebuildHostChannelMaps).
            const int hostCh = ch < kMaxBusChannels ? hostOutputIndex[(size_t) ch] : ch;

            if (hostCh < 0 || hostCh >= numOut)
                continue;

            auto* dest = buffer.getWritePointer (hostCh, written);

            // Canali host oltre quelli di Csound: silenzio.
            if (ch >= csNumChannels)
            {
                juce::FloatVectorOperations::clear (dest, frames);
                continue;
            }

            if (liveListenValid)   // Listen: la variabile ascoltata, su tutte le uscite
                for (int i = 0; i < frames; ++i)
                    dest[i] = (float) liveListenBuffer[(size_t) (ksmpsPos + i)] * csOutScale;
            else
                for (int i = 0; i < frames; ++i)
                    dest[i] = (float) spout[(size_t) (ksmpsPos + i) * (size_t) csNumChannels + (size_t) ch] * csOutScale;
        }

        ksmpsPos += frames;
        written  += frames;

        // 3) spin pieno: un tick di Csound. Consuma spin e produce il nuovo
        //    spout, che verra' letto nei prossimi csKsmps campioni (latenza
        //    = csKsmps, nessun campione perso qualunque sia il block size
        //    dell'host). midiInReadCallback/midiOutWriteCallback vengono
        //    chiamati da Csound qui dentro.
        if (ksmpsPos >= csKsmps)
        {
            ksmpsPos = 0;

            // MIDI scritto da Csound in questo ciclo k: si colloca dove
            // comincia la sua uscita audio, cioe' qui (l'uscita e' in ritardo
            // di un ksmps, la latenza del plug-in). Precisione: un ksmps, non
            // il singolo campione - Csound scrive il MIDI a ogni ciclo k. Un
            // ciclo che si chiude alla fine del blocco va all'ultimo campione.
            midiOutSampleOffset = juce::jmin (written, juce::jmax (0, numSamples - 1));

            const int sectionsBefore = scoreSectionCount.load (std::memory_order_relaxed);
            int perfResult = CsoundAPI::csoundPerformKsmps (cs);

            // Score che gira a vuoto: dopo certi errori Csound passa da una
            // sezione vuota alla successiva a ogni ksmps ("SECTION n: / end of
            // section n"), centinaia di migliaia di messaggi al secondo, finche'
            // l'app non cede. Una score vera cambia sezione al massimo ogni
            // tanto: una nuova sezione in 32 ksmps di fila e' un giro a vuoto.
            // Si ferma il motore con un messaggio chiaro.
            if (scoreSectionCount.load (std::memory_order_relaxed) - sectionsBefore >= 1)
            {
                if (++runawaySectionStrikes > 32)
                {
                    enqueueMessage ("--- Csound is looping over empty score sections (thousands per second): "
                                    "engine stopped. Check the <CsScore> (and the errors above), then press Apply ---");
                    runawaySectionStrikes = 0;
                    perfResult = 1;
                }
            }
            else
                runawaySectionStrikes = 0;

            // valori dal vivo della vista Algorithm (variabili di uno strumento)
            if (liveActive.load (std::memory_order_relaxed))
                liveAfterKsmps (cs);
            else
                liveListenValid = false;
            if (activeNotesWanted.load (std::memory_order_relaxed) && (++activeNotesTick & 7) == 0)
                countActiveNotes (cs);

            // CLIP dei meter audio del Monitor: picco di campione dei canali
            // sorvegliati (al piu' 16 x ksmps confronti, niente lock).
            for (auto& w : audioPeakWatches)
            {
                const cs_float* p = w.ptr.load (std::memory_order_acquire);
                if (p == nullptr)
                    break;
                float m = w.peak.load (std::memory_order_relaxed);
                for (int i = 0; i < csKsmps; ++i)
                    m = juce::jmax (m, std::abs ((float) p[i]) * csOutScale);
                w.peak.store (m, std::memory_order_relaxed);
            }

            if (perfResult != 0)
            {
                // Performance/score terminati: silenzio per il resto del
                // buffer e segnaliamo lo stop.
                buffer.clear (written, numSamples - written);
                ready = false;

                outgoingMidiBuffer = nullptr;
                midiMessages.swapWith (outgoingMidi);

                // Niente callAsync dal thread audio: timerCallback (message
                // thread, ogni kMessageFlushIntervalMs) avvisa i listener.
                engineFinishedPending.store (true);
                return;
            }
        }
    }

    outgoingMidiBuffer = nullptr;
    midiMessages.swapWith (outgoingMidi);
}

//==============================================================================
juce::AudioProcessorEditor* CsoundAudioProcessor::createEditor()
{
    return new CsoundAudioProcessorEditor (*this);
}

//==============================================================================
void CsoundAudioProcessor::setControlChannel (const juce::String& channelName, double value)
{
    if (auto* cs = activeCsound.load())
        CsoundAPI::csoundSetControlChannel (cs, channelName.toRawUTF8(), (cs_float) value);
}

double CsoundAudioProcessor::getControlChannel (const juce::String& channelName) const
{
    if (auto* cs = activeCsound.load())
    {
        int err = 0;
        const cs_float value = CsoundAPI::csoundGetControlChannel (cs, channelName.toRawUTF8(), &err);

        if (err == CSOUND_SUCCESS)
            return (double) value;
    }

    return 0.0;
}

//==============================================================================
juce::String CsoundAudioProcessor::getCsdText() const
{
    const juce::ScopedLock sl (csdTextLock);
    return csdText;
}

juce::String CsoundAudioProcessor::getCsdTextWithSurroundings() const
{
    const juce::ScopedLock sl (csdTextLock);
    return csdPreamble + csdText + csdPostamble;
}

void CsoundAudioProcessor::setCsdText (const juce::String& text)
{
    const juce::ScopedLock sl (csdTextLock);
    csdText = text;
}

void CsoundAudioProcessor::setCsdCodeFromFullText (const juce::String& fullCode)
{
    static const juce::String kSynthOpen  = "<CsoundSynthesizer>";
    static const juce::String kSynthClose = "</CsoundSynthesizer>";

    const auto openAt = fullCode.indexOf (kSynthOpen);
    const auto closeAt = openAt >= 0 ? fullCode.indexOf (openAt, kSynthClose) : -1;

    const juce::ScopedLock sl (csdTextLock);

    if (openAt < 0 || closeAt < 0)
    {
        // Nessun blocco riconoscibile (o troncato): niente da filtrare,
        // tutto il testo e' codice - come prima di questa modifica.
        csdPreamble.clear();
        csdPostamble.clear();
        csdText = fullCode;
        editorDraft.clear();     // codice appena caricato: nessuna bozza
        hasEditorDraft = false;  // (vedi setEditorDraft)
        return;
    }

    const auto blockEnd = closeAt + kSynthClose.length();
    csdPreamble  = fullCode.substring (0, openAt);
    csdText      = fullCode.substring (openAt, blockEnd);
    csdPostamble = fullCode.substring (blockEnd);
    editorDraft.clear();
    hasEditorDraft = false;
}

void CsoundAudioProcessor::setEditorDraft (const juce::String& code)
{
    const juce::ScopedLock sl (csdTextLock);
    editorDraft = code;
    hasEditorDraft = true;
}

juce::String CsoundAudioProcessor::getEditorDraft() const
{
    const juce::ScopedLock sl (csdTextLock);
    return hasEditorDraft ? editorDraft : csdText;
}

//==============================================================================
juce::ValueTree CsoundAudioProcessor::buildParamsStructureTree()
{
    // SOLO la struttura (metadata per-slot): niente testo del codice (nel
    // .csd e' scritto in chiaro prima del tag <CsoundParams>) e niente stato
    // apvts (i VALORI vivono nello stato del progetto, per nome canale -
    // vedi getStateInformation). Il nome radice resta quello storico
    // APE_CSOUND_STATE cosi' i .csd salvati dalle versioni precedenti
    // (che dentro avevano anche un figlio PARAMETERS) restano leggibili da
    // restoreStateFromTree, e viceversa.
    juce::ValueTree state ("APE_CSOUND_STATE");

    // Metadata per-slot (nome canale/range/skew/increment) che apvts non
    // conosce - vedi il commento su ChannelParamSlot in PluginProcessor.h
    // sul perche' non vivono nel parametro apvts stesso.
    {
        const juce::ScopedLock sl (channelParamSlotsLock);
        juce::ValueTree slotsTree ("CHANNEL_PARAM_SLOTS");

        for (int i = 0; i < numChannelParams; ++i)
        {
            const auto& slot = channelParamSlots[(size_t) i];

            if (slot.channelName.isEmpty())
                continue; // slot non assegnato: niente da salvare

            juce::ValueTree slotTree ("SLOT");
            slotTree.setProperty ("index", i, nullptr);
            slotTree.setProperty ("channel", slot.channelName, nullptr);
            slotTree.setProperty ("min", (double) slot.minValue, nullptr);
            slotTree.setProperty ("max", (double) slot.maxValue, nullptr);
            slotTree.setProperty ("default", (double) slot.defaultValue, nullptr);
            slotTree.setProperty ("skew", (double) slot.skew, nullptr);
            slotTree.setProperty ("step", (double) slot.increment, nullptr);
            slotsTree.appendChild (slotTree, nullptr);
        }

        state.appendChild (slotsTree, nullptr);
    }

    // Idem per i 32 slot interi.
    {
        const juce::ScopedLock sl (intParamSlotsLock);
        juce::ValueTree slotsTree ("INT_PARAM_SLOTS");

        for (int i = 0; i < numIntParams; ++i)
        {
            const auto& slot = intParamSlots[(size_t) i];

            if (slot.channelName.isEmpty())
                continue;

            juce::ValueTree slotTree ("SLOT");
            slotTree.setProperty ("index", i, nullptr);
            slotTree.setProperty ("channel", slot.channelName, nullptr);
            slotTree.setProperty ("min", slot.minValue, nullptr);
            slotTree.setProperty ("max", slot.maxValue, nullptr);
            slotTree.setProperty ("default", slot.defaultValue, nullptr);
            slotsTree.appendChild (slotTree, nullptr);
        }

        state.appendChild (slotsTree, nullptr);
    }

    // Idem per i 32 slot booleani.
    {
        const juce::ScopedLock sl (boolParamSlotsLock);
        juce::ValueTree slotsTree ("BOOL_PARAM_SLOTS");

        for (int i = 0; i < numBoolParams; ++i)
        {
            const auto& slot = boolParamSlots[(size_t) i];

            if (slot.channelName.isEmpty())
                continue;

            juce::ValueTree slotTree ("SLOT");
            slotTree.setProperty ("index", i, nullptr);
            slotTree.setProperty ("channel", slot.channelName, nullptr);
            slotTree.setProperty ("default", slot.defaultValue, nullptr);
            if (slot.momentary)
                slotTree.setProperty ("momentary", true, nullptr);
            if (slot.eventLine.isNotEmpty())
                slotTree.setProperty ("event", slot.eventLine, nullptr);
            if (slot.eventOffLine.isNotEmpty())
                slotTree.setProperty ("eventOff", slot.eventOffLine, nullptr);
            slotsTree.appendChild (slotTree, nullptr);
        }

        state.appendChild (slotsTree, nullptr);
    }

    // Idem per i 16 slot a scelta multipla (etichette comprese).
    {
        const juce::ScopedLock sl (choiceParamSlotsLock);
        juce::ValueTree slotsTree ("CHOICE_PARAM_SLOTS");

        for (int i = 0; i < numChoiceParams; ++i)
        {
            const auto& slot = choiceParamSlots[(size_t) i];

            if (slot.channelName.isEmpty())
                continue;

            juce::ValueTree slotTree ("SLOT");
            slotTree.setProperty ("index", i, nullptr);
            slotTree.setProperty ("channel", slot.channelName, nullptr);
            slotTree.setProperty ("defaultIndex", slot.defaultIndex, nullptr);
            slotTree.setProperty ("options", slot.optionLabels.joinIntoString ("\n"), nullptr);
            slotsTree.appendChild (slotTree, nullptr);
        }

        state.appendChild (slotsTree, nullptr);
    }

    // Snapshot dei valori (vedi getNumParameterSnapshots): solo se ce ne
    // sono, cosi' i .csd senza snapshot restano identici a prima.
    {
        const juce::ScopedLock sl (parameterSnapshotsLock);
        if (parameterSnapshots.getNumChildren() > 0)
            state.appendChild (parameterSnapshots.createCopy(), nullptr);
    }

    return state;
}

namespace
{
    // Tag d'appendice che racchiude il mapping dei 64 parametri dentro un
    // .csd altrimenti normale - vedi il commento su saveSessionToFile in
    // PluginProcessor.h sul perche' (Csound stesso ignora tag che non
    // riconosce, quindi il file resta un .csd valido anche senza questo
    // plugin). Scelto un tag "a frase" invece di XML attributes per essere
    // immediato da individuare anche solo guardando il file con un editor
    // di testo qualsiasi.
    const juce::String kParamsTagOpen  = "<apeCsoundParams>";
    const juce::String kParamsTagClose = "</apeCsoundParams>";

    // Nomi degli elementi/attributi dello stato del progetto (NUOVO formato,
    // vedi il commento su getStateInformation in PluginProcessor.h).
    const char* const kStateRoot       = "PluginState";
    const char* const kStateEmbedded   = "EmbeddedCsd";
    const char* const kStateParam      = "P";
    const char* const kStateDraft      = "EditorDraft";
}

//==============================================================================
// Sessione collegata a un file / stato del progetto - vedi il commento esteso
// su getStateInformation in PluginProcessor.h.
juce::File CsoundAudioProcessor::getBaseFolder()
{
   #if JUCE_IOS
    // iOS: l'estensione AUv3 (dentro la DAW) e l'app Standalone sono due
    // sandbox diverse; i .csd devono stare nel contenitore condiviso
    // dell'App Group (abilitato nel .jucer con lo stesso identificatore),
    // altrimenti un file salvato dall'app non si vede dal plugin e
    // viceversa. Se il contenitore non e' disponibile (entitlement
    // mancante) si ripiega sui Documents della singola sandbox.
    auto container = juce::File::getContainerForSecurityApplicationGroupIdentifier (kIOSAppGroupId);
    auto folder = (container != juce::File{} ? container.getChildFile ("Documents")
                                             : juce::File::getSpecialLocation (juce::File::userDocumentsDirectory))
                      .getChildFile ("apeCsound");
   #else
    auto folder = juce::File::getSpecialLocation (juce::File::userDocumentsDirectory)
                      .getChildFile ("apeCsound");
   #endif

    // NON la crea qui (punto 10): la crea il file chooser dell'editor quando
    // serve (vedi getCsdChooserStartDirectory in PluginEditor.cpp).
    return folder;
}

juce::File CsoundAudioProcessor::getCsdFolder()       { return getBaseFolder().getChildFile ("CSD"); }
juce::File CsoundAudioProcessor::getUserCsdFolder()   { return getCsdFolder().getChildFile ("User"); }
juce::File CsoundAudioProcessor::getExamplesFolder()  { return getCsdFolder().getChildFile ("Examples"); }

namespace
{
    // Versione dello zip degli esempi (Resources/Examples.zip, vedi
    // scripts/make_examples_zip.sh): aumentarla quando lo zip cambia, cosi'
    // gli esempi nuovi vengono estratti anche a chi ha gia' la cartella.
    constexpr int kExamplesVersion = 12;  // ... 8: 1.0.5 (MonitorStressTest, MidiOutTest, Csound 7 fixes...)  9: MonitorTest rewritten  10: Monitor tests without attributes (spark only)  11: ButtonTest  12: CsoundQtButtons
    const char* const kExamplesVersionKey = "examplesVersion";
}

bool CsoundAudioProcessor::installExamples (bool overwrite)
{
    auto dest = getExamplesFolder();

    if (! dest.createDirectory())
        return false;

    getUserCsdFolder().createDirectory();

    juce::MemoryInputStream zipStream (BinaryData::Examples_zip, (size_t) BinaryData::Examples_zipSize, false);
    juce::ZipFile zip (zipStream);

    const auto result = zip.uncompressTo (dest, overwrite);

    // Zip creati senza "-X" su macOS: niente cartella __MACOSX tra gli esempi.
    dest.getChildFile ("__MACOSX").deleteRecursively();

    return result.wasOk();
}

void CsoundAudioProcessor::ensureExamplesInstalled()
{
    static bool done = false; // una volta per processo (piu' istanze del plugin)

    if (done)
        return;

    done = true;

    auto& settings = getUserSettings();

    if (settings.getIntValue (kExamplesVersionKey, 0) >= kExamplesVersion
        && getExamplesFolder().isDirectory())
        return;

    if (installExamples (false))
    {
        settings.setValue (kExamplesVersionKey, kExamplesVersion);
        settings.saveIfNeeded();
    }
}

juce::PropertiesFile& CsoundAudioProcessor::getUserSettings()
{
    static std::unique_ptr<juce::PropertiesFile> settings = []
    {
        juce::PropertiesFile::Options options;
        options.applicationName     = ProjectInfo::projectName;
        options.filenameSuffix      = "settings";
        options.folderName          = ProjectInfo::projectName;
        options.osxLibrarySubFolder = "Application Support";
        options.storageFormat       = juce::PropertiesFile::storeAsXML;
        return std::make_unique<juce::PropertiesFile> (options);
    }();

    return *settings;
}

//==============================================================================
// Cartelle di Config > Extra Folders.
//
// Desktop: nelle impostazioni utente (getUserSettings), solo il path.
//
// iOS: in un file di impostazioni CONDIVISO nel contenitore dell'App Group
// (folderSettings), cosi' app Standalone ed estensione AUv3 usano la stessa
// cartella. Per ogni cartella:
//   <key>                 path scelto
//   <key>Bookmark.app     bookmark security-scoped creato dall'app
//   <key>Bookmark.auv3    bookmark creato dall'estensione
// Il bookmark e' per processo: quello creato dall'app potrebbe non
// risolversi nell'estensione (o viceversa). openUserFolder prova prima il
// proprio, poi quello dell'altro processo; se funziona ne crea uno proprio,
// altrimenti avvisa di scegliere la cartella anche qui.
// Due processi possono scrivere lo stesso file: reload() prima di ogni
// lettura e scrittura, e lock fra processi (InterProcessLock).
namespace
{
   #if JUCE_IOS
    const char* const kFolderKeys[] = { CsoundAudioProcessor::kExtraSamplesFolderKey,
                                        CsoundAudioProcessor::kOutputFilesFolderKey,
                                        CsoundAudioProcessor::kExtraAnalysisFolderKey,
                                        CsoundAudioProcessor::kExtraIncludeFolderKey };

    juce::String ownBookmarkKey (const juce::String& key)
    {
        return key + (juce::JUCEApplicationBase::isStandaloneApp() ? "Bookmark.app" : "Bookmark.auv3");
    }

    juce::String otherBookmarkKey (const juce::String& key)
    {
        return key + (juce::JUCEApplicationBase::isStandaloneApp() ? "Bookmark.auv3" : "Bookmark.app");
    }

    juce::PropertiesFile& folderSettings()
    {
        static juce::InterProcessLock lock ("apeCsoundFolderSettings");

        static std::unique_ptr<juce::PropertiesFile> settings = []
        {
            juce::PropertiesFile::Options options;
            options.storageFormat = juce::PropertiesFile::storeAsXML;
            options.processLock   = &lock;

            // Accanto a apeCsound/ (non dentro: non e' un dato dell'utente).
            const auto file = CsoundAudioProcessor::getBaseFolder().getParentDirectory()
                                  .getChildFile ("apeCsound-folders.settings");

            auto props = std::make_unique<juce::PropertiesFile> (file, options);

            // Migrazione: impostazioni salvate prima, per processo.
            auto& old = CsoundAudioProcessor::getUserSettings();
            bool changed = false;

            for (auto* key : kFolderKeys)
            {
                const auto oldBookmark = old.getValue (juce::String (key) + "Bookmark");

                if (old.getValue (key).isNotEmpty() && oldBookmark.isNotEmpty()
                    && props->getValue (key).isEmpty())
                {
                    props->setValue (key, old.getValue (key));
                    props->setValue (ownBookmarkKey (key), oldBookmark);
                    changed = true;
                }

                old.removeValue (key);
                old.removeValue (juce::String (key) + "Bookmark");
            }

            if (changed)
                props->saveIfNeeded();

            old.saveIfNeeded();
            return props;
        }();

        return *settings;
    }

    // Rilettura dal disco. PropertiesFile::reload() AGGIUNGE/aggiorna le
    // chiavi lette ma non toglie quelle che l'altro processo ha cancellato:
    // senza clear() un bookmark rimosso dall'AUv3 resterebbe nella cache
    // dell'app e verrebbe riscritto al suo prossimo salvataggio.
    juce::PropertiesFile& reloadedFolderSettings()
    {
        auto& settings = folderSettings();
        settings.getAllProperties().clear();
        settings.reload();
        return settings;
    }
   #endif
}

juce::File CsoundAudioProcessor::getUserFolderSetting (const char* key)
{
   #if JUCE_IOS
    auto& settings = reloadedFolderSettings(); // l'altro processo (app / AUv3) puo' averla cambiata
   #else
    auto& settings = getUserSettings();
   #endif

    const auto path = settings.getValue (key);

    if (path.isEmpty() || ! juce::File::isAbsolutePath (path))
        return {};

    const juce::File folder (path);

   #if JUCE_IOS
    // Fuori dalla sandbox: senza accesso aperto non si puo' verificare che
    // esista. Basta un bookmark (di uno dei due processi).
    return settings.getValue (ownBookmarkKey (key)).isNotEmpty()
        || settings.getValue (otherBookmarkKey (key)).isNotEmpty() ? folder : juce::File{};
   #else
    return folder.isDirectory() ? folder : juce::File{};
   #endif
}

void CsoundAudioProcessor::setUserFolderSetting (const char* key, const juce::File& folder,
                                                 const juce::MemoryBlock& bookmark)
{
   #if JUCE_IOS
    auto& settings = reloadedFolderSettings();

    if (folder == juce::File{})
    {
        settings.removeValue (key);
        settings.removeValue (ownBookmarkKey (key));
        settings.removeValue (otherBookmarkKey (key));
    }
    else
    {
        // Cartella NUOVA (path diverso): il bookmark dell'altro processo
        // punta alla vecchia e va tolto. Stesso path (bookmark rinnovato): resta.
        if (settings.getValue (key) != folder.getFullPathName())
            settings.removeValue (otherBookmarkKey (key));

        settings.setValue (key, folder.getFullPathName());

        if (bookmark.getSize() > 0)
            settings.setValue (ownBookmarkKey (key), bookmark.toBase64Encoding());
        else
            settings.removeValue (ownBookmarkKey (key));
    }
   #else
    juce::ignoreUnused (bookmark);
    auto& settings = getUserSettings();

    if (folder == juce::File{})
        settings.removeValue (key);
    else
        settings.setValue (key, folder.getFullPathName());
   #endif

    settings.saveIfNeeded();
}

juce::File CsoundAudioProcessor::openUserFolder (const char* key)
{
   #if JUCE_IOS
    const auto folder = getUserFolderSetting (key); // fa gia' reload()

    if (folder == juce::File{})
        return {};

    auto& settings = folderSettings();

    auto tryBookmark = [&folder] (const juce::String& base64) -> std::unique_ptr<SecurityScopedFile::ScopedAccess>
    {
        if (base64.isEmpty())
            return {};

        juce::MemoryBlock bookmark;
        bookmark.fromBase64Encoding (base64);

        auto access = std::make_unique<SecurityScopedFile::ScopedAccess> (bookmark, folder);

        if (! access->active || ! access->resolvedFile.isDirectory())
            return {};

        return access;
    };

    bool own = true;
    auto access = tryBookmark (settings.getValue (ownBookmarkKey (key)));

    if (access == nullptr)
    {
        own = false;
        access = tryBookmark (settings.getValue (otherBookmarkKey (key)));
    }

    if (access == nullptr)
    {
        handleMessage ("Warning: the folder " + folder.getFullPathName()
                       + " (Config > Extra Folders) is not accessible from "
                       + (juce::JUCEApplicationBase::isStandaloneApp() ? "the app" : "the plug-in")
                       + ", using the default one. Choose it again in Config > Extra Folders.");
        return {};
    }

    // Bookmark proprio mancante (cartella scelta dall'altro processo) o da
    // rinnovare (cartella spostata o rinominata): l'accesso adesso e'
    // aperto, se ne crea uno di questo processo.
    if (! own || access->stale)
    {
        const auto fresh = SecurityScopedFile::makeBookmark (access->resolvedFile);
        if (fresh.getSize() > 0)
            setUserFolderSetting (key, access->resolvedFile, fresh);
    }

    auto resolved = access->resolvedFile;
    folderAccess.push_back (std::move (access));
    return resolved;
   #else
    return getUserFolderSetting (key);
   #endif
}

juce::File CsoundAudioProcessor::getCsoundFolder (const juce::String& envName)
{
    auto folder = getBaseFolder().getChildFile (envName);

    if (! folder.isDirectory())
        folder.createDirectory(); // crea anche apeCsound/ se manca

    return folder;
}

juce::File CsoundAudioProcessor::getOutputFilesFolder()
{
    return getCsoundFolder ("SFDIR");
}

juce::File CsoundAudioProcessor::getSamplesFolder()
{
    return getCsoundFolder ("SSDIR");
}

juce::File CsoundAudioProcessor::getLinkedCsdFile() const
{
    const juce::ScopedLock sl (sessionLock);
    return linkedCsdFile;
}

void CsoundAudioProcessor::setLinkedCsdFile (const juce::File& file)
{
    const juce::ScopedLock sl (sessionLock);
    linkedCsdFile = file;
}

juce::String CsoundAudioProcessor::getLinkedCsdDisplayPath() const
{
    const auto file = getLinkedCsdFile();

    if (file == juce::File{})
        return {};

    const auto base = getBaseFolder();
    return file.isAChildOf (base) ? file.getRelativePathFrom (base) : file.getFullPathName();
}

juce::String CsoundAudioProcessor::readSessionFile (const juce::File& file)
{
    // Lettura tramite juce::URL + bookmark (vedi SecurityScopedFile::
    // makeURLWithBookmark): su iOS JUCE apre/chiude l'accesso security-
    // scoped da solo. Senza bookmark e' una normale lettura del file.
    juce::String text;
    {
        auto url = makeFileURL (file);

        if (auto in = url.createInputStream (juce::URL::InputStreamOptions (juce::URL::ParameterHandling::inAddress)
                                                 .withConnectionTimeoutMs (2000)))
        {
            text = in->readEntireStreamAsString();

            if (text.isEmpty())
                handleMessage ("Load: " + url.toString (false) + " read as empty (not downloaded from iCloud yet?)");
        }
        else
        {
            handleMessage ("Load: could not open an input stream for " + url.toString (false) + ", trying direct file access");
            const auto access = accessFile (file);
            text = access->resolvedFile.loadFileAsString();

            if (text.isEmpty())
                handleMessage ("Load: direct read of " + access->resolvedFile.getFullPathName() + " is empty"
                               + (access->active ? "" : " (security-scoped access not granted)"));
        }
    }

    return text.replace ("\r\n", "\n").replace ("\r", "\n");
}

juce::URL CsoundAudioProcessor::makeFileURL (const juce::File& file) const
{
    juce::MemoryBlock bookmark;
    {
        const juce::ScopedLock sl (sessionLock);

        if (file != juce::File{} && file == bookmarkedFile)
        {
            // Stessa sessione del picker: la SUA URL, intatta (schema NP2).
            if (! chooserUrl.isEmpty())
                return chooserUrl;

            bookmark = fileBookmark;
        }
    }

    return SecurityScopedFile::makeURLWithBookmark (file, bookmark);
}

void CsoundAudioProcessor::setFileBookmark (const juce::File& file, const juce::MemoryBlock& bookmark)
{
    const juce::ScopedLock sl (sessionLock);

    if (bookmarkedFile != file)
        chooserUrl = {}; // la URL del picker vale solo per il suo file

    bookmarkedFile = file;
    fileBookmark   = bookmark;
}

void CsoundAudioProcessor::setFileURL (const juce::File& file, const juce::URL& url)
{
    auto copy = url;
    const auto bookmark = SecurityScopedFile::bookmarkFromChooserURL (copy);

    const juce::ScopedLock sl (sessionLock);
    bookmarkedFile = file;
    fileBookmark   = bookmark;
    chooserUrl     = url;
}

std::unique_ptr<SecurityScopedFile::ScopedAccess> CsoundAudioProcessor::accessFile (const juce::File& file) const
{
    juce::MemoryBlock bookmark;
    {
        const juce::ScopedLock sl (sessionLock);

        if (file != juce::File{} && file == bookmarkedFile)
            bookmark = fileBookmark;
    }

    auto access = std::make_unique<SecurityScopedFile::ScopedAccess> (bookmark, file);

    // Bookmark da rinnovare (file spostato/rinominato dall'utente): il
    // path risolto e' quello buono da ora in poi.
    if (access->active && access->stale)
    {
        auto fresh = SecurityScopedFile::makeBookmark (access->resolvedFile);

        if (fresh.getSize() > 0)
        {
            const juce::ScopedLock sl (sessionLock);
            fileBookmark = fresh;
        }
    }

    return access;
}

juce::String CsoundAudioProcessor::computeTextHash (const juce::String& text)
{
    // UTF-8 del testo cosi' com'e': stesso risultato di un `shasum -a 256`
    // sul file, se il file e' stato scritto da saveSessionToFile.
    return juce::SHA256 (text.toRawUTF8(), text.getNumBytesAsUTF8()).toHexString();
}

juce::String CsoundAudioProcessor::buildSessionText()
{
    return buildSessionTextFor (getCsdText());
}

juce::String CsoundAudioProcessor::buildSessionTextFor (const juce::String& rawCodeText)
{
    // Il codice NON deve contenere una sezione <apeCsoundParams> (BUG
    // corretto): incollando un .csd completo nell'editor quella del file
    // incollato restava nel codice, il file salvato ne conteneva DUE e al
    // Load successivo vinceva la prima (quella vecchia), perdendo la
    // mappatura reale. La struttura vera e' solo quella in coda, scritta qui.
    juce::String codeText = rawCodeText;
    for (int open = codeText.indexOf (kParamsTagOpen); open >= 0; open = codeText.indexOf (kParamsTagOpen))
    {
        const int close = codeText.indexOf (open, kParamsTagClose);
        const int end = close >= 0 ? close + kParamsTagClose.length() : codeText.length();
        codeText = codeText.substring (0, open).trimEnd() + codeText.substring (end);
    }

    auto xml = buildParamsStructureTree().createXml();

    // Il codice vero e proprio resta testo Csound PURO in testa - quello
    // che Csound/un editor di testo si aspettano di trovare. La STRUTTURA
    // dei parametri (nome canale/range/skew/increment/default/opzioni per
    // slot) va in appendice, dopo una riga vuota, dentro il tag dedicato -
    // mai mescolata dentro il codice stesso.
    // Preambolo/coda (es. <Cabbage>) rimessi al loro posto attorno al
    // blocco <CsoundSynthesizer> - vedi setCsdCodeFromFullText().
    juce::String preamble, postamble;
    {
        const juce::ScopedLock sl (csdTextLock);
        preamble  = csdPreamble;
        postamble = csdPostamble;
    }

    // trimEnd(): salvataggio e ricaricamento devono produrre lo STESSO testo
    // (il loader taglia gli spazi prima di <apeCsoundParams>) - altrimenti
    // l'hash di un file appena salvato non coincideva con quello dopo il
    // ricaricamento, con un falso "changed on disk" alla riapertura.
    juce::String text;
    text << (preamble + codeText + postamble).trimEnd() << "\n\n"
         << kParamsTagOpen << "\n"
         << (xml != nullptr ? xml->toString() : juce::String()) << "\n"
         << kParamsTagClose << "\n";
    return text;
}

juce::String CsoundAudioProcessor::getSessionBaselineHash() const
{
    const juce::ScopedLock sl (sessionLock);
    return sessionBaselineHash;
}

void CsoundAudioProcessor::updateSessionBaselineHash()
{
    const auto hash = computeTextHash (buildSessionText());
    const juce::ScopedLock sl (sessionLock);
    sessionBaselineHash = hash;
}

bool CsoundAudioProcessor::isLinkedFileMissing() const
{
    const juce::ScopedLock sl (sessionLock);
    return linkedFileMissing;
}

bool CsoundAudioProcessor::wasRestoredDirty() const
{
    const juce::ScopedLock sl (sessionLock);
    return restoredDirty;
}

juce::String CsoundAudioProcessor::getRestoredSessionHash() const
{
    const juce::ScopedLock sl (sessionLock);
    return restoredSessionHash;
}

void CsoundAudioProcessor::notifySessionEditedByUndoRedo (bool structureReplaced)
{
    jassert (juce::MessageManager::existsAndIsCurrentThread());
    listeners.call ([structureReplaced] (Listener& l) { l.sessionEditedByUndoRedo (structureReplaced); });
}

bool CsoundAudioProcessor::isSessionDirty()
{
    if (! isSessionLinked() || isLinkedFileMissing())
        return true;

    return computeTextHash (buildSessionTextFor (getEditorDraft())) != getSessionBaselineHash();
}

void CsoundAudioProcessor::unlinkSession()
{
    const juce::ScopedLock sl (sessionLock);
    linkedCsdFile = juce::File();
    linkedFileModTimeAtLoad = juce::Time();
    linkedFileMissing = false;
    restoredDirty = false;
}

CsoundAudioProcessor::SessionSnapshot CsoundAudioProcessor::captureSessionSnapshot()
{
    SessionSnapshot snap;
    snap.structure = buildParamsStructureTree();

    auto captureValues = [this, &snap] (int count, juce::String (*idFn) (int))
    {
        for (int i = 0; i < count; ++i)
            if (auto* param = apvts.getParameter (idFn (i)))
                snap.values.push_back (param->getValue());
            else
                snap.values.push_back (-1.0f);
    };
    captureValues (numChannelParams, &CsoundAudioProcessor::getChannelParamID);
    captureValues (numIntParams,     &CsoundAudioProcessor::getIntParamID);
    captureValues (numBoolParams,    &CsoundAudioProcessor::getBoolParamID);
    captureValues (numChoiceParams,  &CsoundAudioProcessor::getChoiceParamID);

    {
        const juce::ScopedLock sl (csdTextLock);
        snap.preamble  = csdPreamble;
        snap.postamble = csdPostamble;
    }

    const juce::ScopedLock sl (sessionLock);
    snap.linkedFile    = linkedCsdFile;
    snap.linkedModTime = linkedFileModTimeAtLoad;
    snap.baselineHash  = sessionBaselineHash;
    snap.fileMissing   = linkedFileMissing;
    snap.restoredDirty = restoredDirty;
    return snap;
}

void CsoundAudioProcessor::restoreSessionSnapshot (const SessionSnapshot& snap)
{
    // Solo struttura + preambolo/coda + collegamento: il codice in
    // esecuzione e la bozza NON si toccano qui (la bozza segue da sola il
    // document dell'editor, che il chiamante riporta indietro/avanti).
    applyParamsStructureTree (snap.structure);

    // Valori, nello stesso ordine di captureSessionSnapshot.
    {
        size_t k = 0;
        auto restoreValues = [this, &snap, &k] (int count, juce::String (*idFn) (int))
        {
            for (int i = 0; i < count; ++i, ++k)
                if (k < snap.values.size() && snap.values[k] >= 0.0f)
                    if (auto* param = apvts.getParameter (idFn (i)))
                        param->setValueNotifyingHost (snap.values[k]);
        };
        restoreValues (numChannelParams, &CsoundAudioProcessor::getChannelParamID);
        restoreValues (numIntParams,     &CsoundAudioProcessor::getIntParamID);
        restoreValues (numBoolParams,    &CsoundAudioProcessor::getBoolParamID);
        restoreValues (numChoiceParams,  &CsoundAudioProcessor::getChoiceParamID);
    }

    {
        const juce::ScopedLock sl (csdTextLock);
        csdPreamble  = snap.preamble;
        csdPostamble = snap.postamble;
    }

    const juce::ScopedLock sl (sessionLock);
    linkedCsdFile           = snap.linkedFile;
    linkedFileModTimeAtLoad = snap.linkedModTime;
    sessionBaselineHash     = snap.baselineHash;
    linkedFileMissing       = snap.fileMissing;
    restoredDirty           = snap.restoredDirty;
}

void CsoundAudioProcessor::resetParameterValuesToDefaults()
{
    // Stessa conversione a normalizzato 0..1 usata ovunque per
    // setValueNotifyingHost (vedi normalizeChannelParam/normalizeIntParam).
    auto push = [] (juce::RangedAudioParameter* param, float normalized)
    {
        if (param != nullptr)
            param->setValueNotifyingHost (juce::jlimit (0.0f, 1.0f, normalized));
    };

    for (int i = 0; i < numChannelParams; ++i)
    {
        const auto slot = getChannelParamSlot (i);
        if (slot.channelName.isNotEmpty())
            push (apvts.getParameter (getChannelParamID (i)), normalizeChannelParam (slot, (double) slot.defaultValue));
    }

    for (int i = 0; i < numIntParams; ++i)
    {
        const auto slot = getIntParamSlot (i);
        if (slot.channelName.isNotEmpty())
            push (apvts.getParameter (getIntParamID (i)), normalizeIntParam (slot, (double) slot.defaultValue));
    }

    for (int i = 0; i < numBoolParams; ++i)
    {
        const auto slot = getBoolParamSlot (i);
        if (slot.channelName.isNotEmpty())
            push (apvts.getParameter (getBoolParamID (i)), slot.startsOn() ? 1.0f : 0.0f);
    }

    for (int i = 0; i < numChoiceParams; ++i)
    {
        const auto slot = getChoiceParamSlot (i);
        if (slot.channelName.isNotEmpty())
            push (apvts.getParameter (getChoiceParamID (i)),
                  maxChoiceOptions > 1 ? (float) slot.defaultIndex / (float) (maxChoiceOptions - 1) : 0.0f);
    }
}

void CsoundAudioProcessor::resolveHostTransportChannels (CSOUND* cs)
{
    auto& t = transportChannels;
    {
        auto resolve = [cs] (const char* name) -> cs_float*
        {
            void* p = nullptr;
            if (CsoundAPI::csoundGetChannelPtr == nullptr
                || CsoundAPI::csoundGetChannelPtr (cs, &p, name, CSOUND_CONTROL_CHANNEL | CSOUND_INPUT_CHANNEL) != 0)
                return nullptr;
            return static_cast<cs_float*> (p);
        };

        t.bpm       = resolve ("HOST_BPM");
        t.playing   = resolve ("IS_PLAYING");
        t.recording = resolve ("IS_RECORDING");
        t.seconds   = resolve ("TIME_IN_SECONDS");
        t.samples   = resolve ("TIME_IN_SAMPLES");
        t.ppq       = resolve ("HOST_PPQ_POS");
        t.ppqBar    = resolve ("HOST_PPQ_BAR_START");
        t.sigNum    = resolve ("TIME_SIG_NUM");
        t.sigDenom  = resolve ("TIME_SIG_DENOM");
        t.resolvedFor = cs;

        if (t.bpm != nullptr)      *t.bpm = 120;
        if (t.sigNum != nullptr)   *t.sigNum = 4;
        if (t.sigDenom != nullptr) *t.sigDenom = 4;
    }
}

void CsoundAudioProcessor::pushHostTransportToCsound (CSOUND* cs)
{
    auto& t = transportChannels;
    if (t.resolvedFor != cs)
        return; // motore non ancora passato da resolveHostTransportChannels()

    auto set = [] (cs_float* p, double v) { if (p != nullptr) *p = (cs_float) v; };

    auto* playHead = getPlayHead();
    if (playHead == nullptr)
        return;

    const auto pos = playHead->getPosition();
    if (! pos.hasValue())
        return;

    if (auto bpm = pos->getBpm())              set (t.bpm, *bpm);
    set (t.playing,   pos->getIsPlaying()   ? 1.0 : 0.0);
    set (t.recording, pos->getIsRecording() ? 1.0 : 0.0);
    if (auto s = pos->getTimeInSeconds())      set (t.seconds, *s);
    if (auto s = pos->getTimeInSamples())      set (t.samples, (double) *s);
    if (auto p = pos->getPpqPosition())        set (t.ppq, *p);
    if (auto p = pos->getPpqPositionOfLastBarStart()) set (t.ppqBar, *p);
    if (auto sig = pos->getTimeSignature())  { set (t.sigNum, sig->numerator); set (t.sigDenom, sig->denominator); }
}

void CsoundAudioProcessor::refreshFtableGraphs()
{
    auto* cs = activeCsound.load();
    if (cs == nullptr || ! ready.load() || CsoundAPI::csoundGetTable == nullptr)
        return;

    std::vector<CsoundGraphStore::FtableSlot> slots;
    graphStore.ftableSlots (slots);

    for (const auto& s : slots)
    {
        cs_float* data = nullptr;
        const int len = CsoundAPI::csoundGetTable (cs, &data, s.tableNumber);
        if (len <= 0 || data == nullptr)
            continue;

        // Checksum a passo fisso (max 1024 letture) + massimo assoluto: la
        // tabella puo' essere scritta dal thread audio nel frattempo, ma per
        // un grafico una lettura "sporca" e' innocua.
        const int stride = juce::jmax (1, len / 1024);
        double sum = 0.0, absMax = 0.0;
        for (int i = 0; i < len; i += stride)
        {
            sum += (double) data[i] * (double) (i % 7 + 1);
            absMax = juce::jmax (absMax, std::abs ((double) data[i]));
        }

        auto it = ftableChecksums.find (s.tableNumber);
        if (it != ftableChecksums.end() && it->second == sum)
            continue;
        ftableChecksums[s.tableNumber] = sum;

        for (int i = 0; i < len; ++i)
            absMax = juce::jmax (absMax, std::abs ((double) data[i]));

        graphStore.draw (s.slotPlusOne, data, len, absMax, s.polarity);
    }
}

bool CsoundAudioProcessor::isReservedHostChannel (const juce::String& name) const
{
    static const char* const reserved[] = { "HOST_BPM", "IS_PLAYING", "IS_RECORDING", "TIME_IN_SECONDS", "TIME_IN_SAMPLES",
                                            "HOST_PPQ_POS", "HOST_PPQ_BAR_START", "TIME_SIG_NUM", "TIME_SIG_DENOM",
                                            "CSD_DIR", "CSD_PATH" };
    for (auto* r : reserved)
        if (name == r)
            return true;
    return name.startsWith ("__ape");   // canali interni di apeCsound
}

std::vector<CsoundAudioProcessor::MonitorChannel> CsoundAudioProcessor::listMonitorChannels()
{
    std::vector<MonitorChannel> out;
    auto* cs = activeCsound.load();
    if (cs == nullptr || ! ready.load() || CsoundAPI::csoundListChannels == nullptr)
        return out;

    controlChannelInfo_t* list = nullptr;
    const int n = CsoundAPI::csoundListChannels (cs, &list);
    if (n <= 0 || list == nullptr)
        return out;
    const auto codeText = getCsdTextWithSurroundings();   // vedi isTypedChannelLeftover

    // Elenco degli identChannel Cabbage, rifatto a ogni nuovo motore
    // (vedi CsoundMonitorLayout.h).
    if (const auto gen = engineGeneration.load(); gen != monitorIdentChannelsGeneration)
    {
        monitorIdentChannelsGeneration = gen;
        monitorIdentChannels = csoundMonitor::cabbageIdentChannels (getCsdTextWithSurroundings());
    }

    for (int i = 0; i < n; ++i)
    {
        const auto& info = list[i];
        const int type = info.type & CSOUND_CHANNEL_TYPE_MASK;
        const bool isOutput = (info.type & CSOUND_OUTPUT_CHANNEL) != 0;
        if (! isOutput || info.name == nullptr)
            continue;
        if (type != CSOUND_CONTROL_CHANNEL && type != CSOUND_STRING_CHANNEL && type != CSOUND_AUDIO_CHANNEL)
            continue;   // pvs: no

        const juce::String name (juce::CharPointer_UTF8 (info.name));
        if (name.isEmpty() || isReservedHostChannel (name))
            continue;
        if (isTypedChannelLeftover (name, codeText))
            continue;   // "a", "ap" mentre si scriveva il nome "ape"
        // identChannel di Cabbage (messaggi GUI come "colour(...)"): fuori -
        // sia quelli dichiarati nel <Cabbage>, sia quelli riconosciuti dal
        // contenuto ("visible(1), bounds(...)" scritti a nomi costruiti con
        // sprintfk), che vengono ricordati per questo motore.
        if (type == CSOUND_STRING_CHANNEL)
        {
            if (monitorIdentChannels.contains (name))
                continue;
            if (CsoundAPI::csoundGetStringChannel != nullptr)
            {
                char buffer[512] = { 0 };
                CsoundAPI::csoundGetStringChannel (cs, info.name, buffer);
                buffer[sizeof (buffer) - 1] = 0;
                if (csoundMonitor::isCabbageGuiMessage (juce::String (juce::CharPointer_UTF8 (buffer))))
                {
                    monitorIdentChannels.add (name);
                    continue;
                }
            }
        }
        // Un parametro del pannello (anche se il codice lo scrive con chnset:
        // e' gia' visibile come slider) - vedi isChannelNameUsedElsewhere.
        if (isChannelNameUsedElsewhere (name, -1, -1))
            continue;

        MonitorChannel ch;
        ch.name = name;
        ch.isString = type == CSOUND_STRING_CHANNEL;
        ch.isAudio  = type == CSOUND_AUDIO_CHANNEL;
        if (ch.isAudio)
        {
            // Canale audio (chnset asig, "x"): puntatore al buffer di ksmps
            // campioni; il Monitor ne legge l'RMS dal message thread (una
            // lettura "sporca" mentre il thread audio scrive e' innocua per
            // un meter, e nessun lock tocca l'audio).
            void* p = nullptr;
            if (CsoundAPI::csoundGetChannelPtr != nullptr
                && CsoundAPI::csoundGetChannelPtr (cs, &p, info.name, CSOUND_AUDIO_CHANNEL | CSOUND_OUTPUT_CHANNEL) == 0)
                ch.valuePtr = static_cast<cs_float*> (p);
        }
        else if (! ch.isString)
        {
            ch.hasHints = info.hints.behav != CSOUND_CONTROL_CHANNEL_NO_HINTS && info.hints.max > info.hints.min;
            ch.hintMin = info.hints.min;
            ch.hintMax = info.hints.max;
            if (info.hints.behav != CSOUND_CONTROL_CHANNEL_NO_HINTS && info.hints.attributes != nullptr)
                ch.attributes = juce::String (juce::CharPointer_UTF8 (info.hints.attributes));
            void* p = nullptr;
            if (CsoundAPI::csoundGetChannelPtr != nullptr
                && CsoundAPI::csoundGetChannelPtr (cs, &p, info.name, CSOUND_CONTROL_CHANNEL | CSOUND_OUTPUT_CHANNEL) == 0)
                ch.valuePtr = static_cast<cs_float*> (p);
        }
        out.push_back (ch);
    }

    CsoundAPI::csoundDeleteChannelList (cs, list);
    return out;
}

std::vector<csoundChannels::Info> CsoundAudioProcessor::listAllChannels()
{
    using namespace csoundChannels;
    std::vector<Info> out;
    auto* cs = activeCsound.load();
    if (cs == nullptr || ! ready.load() || CsoundAPI::csoundListChannels == nullptr)
        return out;

    controlChannelInfo_t* list = nullptr;
    const int n = CsoundAPI::csoundListChannels (cs, &list);
    if (n <= 0 || list == nullptr)
        return out;
    const auto codeText = getCsdTextWithSurroundings();   // vedi isTypedChannelLeftover

    for (int i = 0; i < n; ++i)
    {
        const auto& info = list[i];
        if (info.name == nullptr)
            continue;

        Info d;
        d.name = juce::String (juce::CharPointer_UTF8 (info.name));
        if (d.name.isEmpty() || isTypedChannelLeftover (d.name, codeText))
            continue;

        switch (info.type & CSOUND_CHANNEL_TYPE_MASK)
        {
            case CSOUND_CONTROL_CHANNEL: d.type = Type::control; break;
            case CSOUND_STRING_CHANNEL:  d.type = Type::string;  break;
            case CSOUND_AUDIO_CHANNEL:   d.type = Type::audio;   break;
            case CSOUND_PVS_CHANNEL:     d.type = Type::pvs;     break;
            default:                     d.type = Type::other;   break;
        }
        d.input  = (info.type & CSOUND_INPUT_CHANNEL)  != 0;
        d.output = (info.type & CSOUND_OUTPUT_CHANNEL) != 0;

        if (d.type == Type::control && info.hints.behav != CSOUND_CONTROL_CHANNEL_NO_HINTS)
        {
            d.hasHints    = info.hints.max > info.hints.min;
            d.hintMin     = info.hints.min;
            d.hintMax     = info.hints.max;
            d.hintDefault = info.hints.dflt;
        }

        // Di che parametro si tratta (se lo e').
        for (int k = 0; k < numChannelParams && d.parameterKind.isEmpty(); ++k)
            if (getChannelParamSlot (k).channelName == d.name) d.parameterKind = "Float";
        for (int k = 0; k < numIntParams && d.parameterKind.isEmpty(); ++k)
            if (getIntParamSlot (k).channelName == d.name) d.parameterKind = "Int";
        for (int k = 0; k < numBoolParams && d.parameterKind.isEmpty(); ++k)
            if (getBoolParamSlot (k).channelName == d.name) d.parameterKind = "Bool";
        for (int k = 0; k < numChoiceParams && d.parameterKind.isEmpty(); ++k)
            if (getChoiceParamSlot (k).channelName == d.name) d.parameterKind = "Choice";

        d.origin = classify (d.parameterKind.isNotEmpty(), isReservedHostChannel (d.name), d.input, d.output);
        out.push_back (d);
    }

    CsoundAPI::csoundDeleteChannelList (cs, list);
    sortForDisplay (out);
    return out;
}

juce::String CsoundAudioProcessor::readChannelValueText (const csoundChannels::Info& info)
{
    using namespace csoundChannels;
    auto* cs = activeCsound.load();
    if (cs == nullptr || ! ready.load() || CsoundAPI::csoundGetChannelPtr == nullptr)
        return {};

    const int dir = (info.input ? CSOUND_INPUT_CHANNEL : 0) | (info.output ? CSOUND_OUTPUT_CHANNEL : 0);

    if (info.type == Type::string)
    {
        MonitorChannel ch; ch.name = info.name; ch.isString = true;
        return "\"" + readMonitorString (ch) + "\"";
    }

    void* p = nullptr;
    if (info.type == Type::control)
    {
        if (CsoundAPI::csoundGetChannelPtr (cs, &p, info.name.toRawUTF8(), CSOUND_CONTROL_CHANNEL | dir) != 0 || p == nullptr)
            return {};
        const double v = (double) *static_cast<cs_float*> (p);
        auto t = juce::String (v, 4);
        if (t.containsChar ('.')) t = t.trimCharactersAtEnd ("0").trimCharactersAtEnd (".");
        return t == "-0" ? juce::String ("0") : t;
    }

    if (info.type == Type::audio && csKsmps > 0)
    {
        if (CsoundAPI::csoundGetChannelPtr (cs, &p, info.name.toRawUTF8(), CSOUND_AUDIO_CHANNEL | dir) != 0 || p == nullptr)
            return {};
        const auto* a = static_cast<const cs_float*> (p);
        double sum = 0.0;
        for (int i = 0; i < csKsmps; ++i) sum += (double) a[i] * (double) a[i];
        const double rms = std::sqrt (sum / (double) csKsmps);
        return "rms " + juce::String (rms > 1e-6 ? 20.0 * std::log10 (rms) : -120.0, 1) + " dB";
    }

    return "-";
}

bool CsoundAudioProcessor::mapChannelToParameter (const juce::String& name, int kind)
{
    if (name.isEmpty() || isChannelNameUsedElsewhere (name, -1, -1) || isReservedHostChannel (name))
        return false;

    // Hint e valore corrente dal motore (se c'e').
    bool hasHints = false;
    double hintMin = 0.0, hintMax = 1.0, hintDefault = 0.0, current = 0.0;
    for (const auto& d : listAllChannels())
        if (d.name == name)
        {
            hasHints = d.hasHints; hintMin = d.hintMin; hintMax = d.hintMax; hintDefault = d.hintDefault;
            current = readChannelValueText (d).getDoubleValue();
            break;
        }

    auto pushDefault = [this] (const juce::String& id)
    {
        if (auto* p = apvts.getParameter (id))
            p->setValueNotifyingHost (p->getDefaultValue());
    };

    switch (kind)
    {
        case 0:
            for (int i = 0; i < numChannelParams; ++i)
                if (getChannelParamSlot (i).channelName.isEmpty())
                {
                    ChannelParamSlot slot;
                    slot.channelName  = name;
                    slot.minValue     = (float) (hasHints ? hintMin : juce::jmin (0.0, current));
                    slot.maxValue     = (float) (hasHints ? hintMax : juce::jmax (1.0, current));
                    slot.defaultValue = (float) juce::jlimit ((double) slot.minValue, (double) slot.maxValue, hasHints ? hintDefault : current);
                    setChannelParamSlot (i, slot);
                    pushDefault (getChannelParamID (i));
                    notifySessionEditedByUndoRedo (false);
                    return true;
                }
            return false;

        case 1:
            for (int i = 0; i < numIntParams; ++i)
                if (getIntParamSlot (i).channelName.isEmpty())
                {
                    IntParamSlot slot;
                    slot.channelName  = name;
                    slot.minValue     = hasHints ? (int) hintMin : 0;
                    slot.maxValue     = hasHints ? (int) hintMax : juce::jmax (127, (int) current);
                    slot.defaultValue = juce::jlimit (slot.minValue, slot.maxValue, (int) (hasHints ? hintDefault : current));
                    setIntParamSlot (i, slot);
                    pushDefault (getIntParamID (i));
                    notifySessionEditedByUndoRedo (false);
                    return true;
                }
            return false;

        case 2:
            for (int i = 0; i < numBoolParams; ++i)
                if (getBoolParamSlot (i).channelName.isEmpty())
                {
                    BoolParamSlot slot;
                    slot.channelName  = name;
                    slot.defaultValue = (hasHints ? hintDefault : current) >= 0.5;
                    setBoolParamSlot (i, slot);
                    pushDefault (getBoolParamID (i));
                    notifySessionEditedByUndoRedo (false);
                    return true;
                }
            return false;

        case 3:
            for (int i = 0; i < numChoiceParams; ++i)
                if (getChoiceParamSlot (i).channelName.isEmpty())
                {
                    ChoiceParamSlot slot;
                    slot.channelName = name;
                    const int count = hasHints ? juce::jlimit (2, maxChoiceOptions, (int) hintMax) : 4;
                    for (int o = 0; o < count; ++o) slot.optionLabels.add (juce::String (o + 1));
                    slot.defaultIndex = juce::jlimit (0, count - 1, (int) (hasHints ? hintDefault : current) - 1);
                    setChoiceParamSlot (i, slot);
                    pushDefault (getChoiceParamID (i));
                    notifySessionEditedByUndoRedo (false);
                    return true;
                }
            return false;

        default:
            return false;
    }
}

bool CsoundAudioProcessor::unmapChannelParameter (const juce::String& name)
{
    if (name.isEmpty())
        return false;

    for (int i = 0; i < numChannelParams; ++i)
        if (getChannelParamSlot (i).channelName == name) { setChannelParamSlot (i, {}); notifySessionEditedByUndoRedo (false); return true; }
    for (int i = 0; i < numIntParams; ++i)
        if (getIntParamSlot (i).channelName == name)     { setIntParamSlot (i, {});     notifySessionEditedByUndoRedo (false); return true; }
    for (int i = 0; i < numBoolParams; ++i)
        if (getBoolParamSlot (i).channelName == name)    { setBoolParamSlot (i, {});    notifySessionEditedByUndoRedo (false); return true; }
    for (int i = 0; i < numChoiceParams; ++i)
        if (getChoiceParamSlot (i).channelName == name)  { setChoiceParamSlot (i, {});  notifySessionEditedByUndoRedo (false); return true; }
    return false;
}

double CsoundAudioProcessor::readMonitorValue (const MonitorChannel& ch) const
{
    if (ch.valuePtr == nullptr || activeCsound.load() == nullptr || ! ready.load())
        return 0.0;
    if (ch.isAudio)
        return csoundMonitor::blockPeak (ch.valuePtr, csKsmps) * (double) csOutScale;   // picco dell'ultimo blocco, 1 = 0 dBFS
    return (double) *ch.valuePtr;
}

void CsoundAudioProcessor::setAudioPeakWatches (const std::vector<cs_float*>& channelPtrs, std::uint64_t engine)
{
    if (engine == 0 || engine != getEngineIdentity())
    {
        clearAudioPeakWatches();
        return;
    }
    for (int i = 0; i < kMaxAudioPeakWatches; ++i)
    {
        auto& w = audioPeakWatches[(size_t) i];
        cs_float* p = i < (int) channelPtrs.size() ? channelPtrs[(size_t) i] : nullptr;
        if (w.ptr.load() != p)
        {
            w.peak.store (0.0f);
            w.ptr.store (p, std::memory_order_release);
        }
    }
}

float CsoundAudioProcessor::takeAudioPeak (const cs_float* channelPtr)
{
    if (channelPtr == nullptr)
        return -1.0f;
    for (auto& w : audioPeakWatches)
    {
        const cs_float* p = w.ptr.load();
        if (p == nullptr)
            break;
        if (p == channelPtr)
            return w.peak.exchange (0.0f);
    }
    return -1.0f;
}

juce::String CsoundAudioProcessor::readMonitorString (const MonitorChannel& ch) const
{
    auto* cs = activeCsound.load();
    if (cs == nullptr || ! ready.load() || CsoundAPI::csoundGetStringChannel == nullptr)
        return {};
    char buffer[1024] = { 0 };
    CsoundAPI::csoundGetStringChannel (cs, ch.name.toRawUTF8(), buffer);
    buffer[sizeof (buffer) - 1] = 0;
    return juce::String (juce::CharPointer_UTF8 (buffer));
}

bool CsoundAudioProcessor::evaluateCode (const juce::String& text)
{
    auto* cs = activeCsound.load();
    if (cs == nullptr || ! ready.load())
    {
        enqueueMessage ("--- Evaluate: the engine is not running (press Apply first) ---");
        return false;
    }

    juce::StringArray lines;
    lines.addLines (text);

    // Un'istruzione di score: lettera singola seguita da spazio/cifra/fine
    // riga ("i 3 0 1", "i3 0 1", "f1 0 1024 10 1", "e"). Tutto il resto e'
    // orchestra ("instr", "schedule(...)", "gk = ...").
    auto isScoreLine = [] (const juce::String& line)
    {
        if (line.isEmpty())
            return false;
        const auto c = line[0];
        if (juce::String ("ifeatsqdbxyrmnvCB").indexOfChar (c) < 0)
            return false;
        if (line.length() == 1)
            return true;
        const auto next = line[1];
        if (! (next == ' ' || next == '\t' || juce::CharacterFunctions::isDigit (next) || next == '-' || next == '.' || next == '"'))
            return false;

        // "a1 oscil 0.3, 440" / "i1 = p4" sono orchestra: una riga di score
        // ha solo numeri, stringhe, "+" "." "^" "~" "<" ">" "[" "]" e
        // macro $..., mai "=" ne' parole (opcode, variabili) dopo il primo
        // token.
        if (line.containsChar ('='))
            return false;

        int p = 1;
        while (p < line.length() && juce::CharacterFunctions::isDigit (line[p])) ++p;
        bool inString = false;
        for (; p < line.length(); ++p)
        {
            const auto c = line[p];
            if (c == '"') { inString = ! inString; continue; }
            if (inString) continue;
            if (c == '$') { while (p + 1 < line.length() && (juce::CharacterFunctions::isLetterOrDigit (line[p + 1]) || line[p + 1] == '_' || line[p + 1] == '.')) ++p; continue; }
            if (juce::CharacterFunctions::isLetter (c) && c != 'p' && c != 'n' && c != 'e' && c != 'E')
                return false; // "p"/"n" (p-field ref, next-p), "e" di notazione esponenziale
        }
        return true;
    };

    juce::String orc, score;
    int scoreLines = 0;

    for (const auto& raw : lines)
    {
        const auto line = raw.trim();
        const auto code = line.upToFirstOccurrenceOf (";", false, false).trim();

        if (isScoreLine (code))
        {
            score << code << "\n";
            ++scoreLines;
        }
        else
        {
            orc << raw << "\n";
        }
    }

    if (orc.trim().isNotEmpty())
    {
        const int result = CsoundAPI::csoundCompileOrc (cs, orc.toRawUTF8(), 1);
        if (result != 0)
        {
            enqueueMessage ("--- Evaluate: orchestra code NOT accepted (see errors above) ---");
            return false;
        }
    }

    if (scoreLines > 0)
        CsoundAPI::csoundEventString (cs, score.toRawUTF8(), 1);

    juce::String note ("--- Evaluated");
    if (orc.trim().isNotEmpty()) note << " orchestra code";
    if (scoreLines > 0) note << (orc.trim().isNotEmpty() ? " + " : " ") << scoreLines << (scoreLines == 1 ? " score event" : " score events");
    note << " ---";
    enqueueMessage (note.toRawUTF8());
    return true;
}

void CsoundAudioProcessor::resetParameterValueToDefault (int kind, int index)
{
    auto push = [] (juce::RangedAudioParameter* param, float normalized)
    {
        if (param != nullptr)
            param->setValueNotifyingHost (juce::jlimit (0.0f, 1.0f, normalized));
    };

    switch (kind)
    {
        case 0: { const auto s = getChannelParamSlot (index); push (apvts.getParameter (getChannelParamID (index)), normalizeChannelParam (s, (double) s.defaultValue)); break; }
        case 1: { const auto s = getIntParamSlot (index);     push (apvts.getParameter (getIntParamID (index)),     normalizeIntParam (s, (double) s.defaultValue)); break; }
        case 2: { const auto s = getBoolParamSlot (index);    push (apvts.getParameter (getBoolParamID (index)),    s.startsOn() ? 1.0f : 0.0f); break; }
        case 3: { const auto s = getChoiceParamSlot (index);  push (apvts.getParameter (getChoiceParamID (index)),
                                                                     maxChoiceOptions > 1 ? (float) s.defaultIndex / (float) (maxChoiceOptions - 1) : 0.0f); break; }
        default: break;
    }
}

void CsoundAudioProcessor::randomizeParameterValue (int kind, int index)
{
    auto& rng = juce::Random::getSystemRandom();

    auto push = [] (juce::RangedAudioParameter* param, float normalized)
    {
        if (param != nullptr)
            param->setValueNotifyingHost (juce::jlimit (0.0f, 1.0f, normalized));
    };

    switch (kind)
    {
        case 0:
            if (getChannelParamSlot (index).channelName.isNotEmpty())
                push (apvts.getParameter (getChannelParamID (index)), rng.nextFloat());
            break;

        case 1:
        {
            const auto s = getIntParamSlot (index);
            if (s.channelName.isNotEmpty())
            {
                const int lo = juce::jmin (s.minValue, s.maxValue), hi = juce::jmax (s.minValue, s.maxValue);
                push (apvts.getParameter (getIntParamID (index)), normalizeIntParam (s, (double) (lo + rng.nextInt (hi - lo + 1))));
            }
            break;
        }

        case 2:
            // Un Momentary non si randomizza (resterebbe "premuto"), un
            // Toggle con EVENT neanche (lancerebbe eventi a caso).
            if (const auto s = getBoolParamSlot (index); s.channelName.isNotEmpty() && ! s.momentary && ! s.hasEvents())
                push (apvts.getParameter (getBoolParamID (index)), rng.nextBool() ? 1.0f : 0.0f);
            break;

        case 3:
        {
            const auto s = getChoiceParamSlot (index);
            if (s.channelName.isNotEmpty())
            {
                const int n = juce::jmax (1, s.optionLabels.size());
                push (apvts.getParameter (getChoiceParamID (index)),
                      maxChoiceOptions > 1 ? (float) rng.nextInt (n) / (float) (maxChoiceOptions - 1) : 0.0f);
            }
            break;
        }

        default: break;
    }
}

void CsoundAudioProcessor::randomizeAllParameterValues()
{
    for (int i = 0; i < numChannelParams; ++i) randomizeParameterValue (0, i);
    for (int i = 0; i < numIntParams;     ++i) randomizeParameterValue (1, i);
    for (int i = 0; i < numBoolParams;    ++i) randomizeParameterValue (2, i);
    for (int i = 0; i < numChoiceParams;  ++i) randomizeParameterValue (3, i);
}

bool CsoundAudioProcessor::hasLinkedFileChangedOnDisk() const
{
    juce::File file;
    juce::Time modTimeAtLoad;
    {
        const juce::ScopedLock sl (sessionLock);
        file = linkedCsdFile;
        modTimeAtLoad = linkedFileModTimeAtLoad;
    }

    if (file == juce::File{})
        return false;

    const auto access = accessFile (file);
    const auto& real = access->resolvedFile;

    if (! real.existsAsFile())
        return false;

    // Data sconosciuta (es. il file mancava al ripristino ed e' ricomparso):
    // non sappiamo cosa contenga rispetto alla sessione - meglio chiedere.
    if (modTimeAtLoad == juce::Time())
        return true;

    return real.getLastModificationTime() != modTimeAtLoad;
}

void CsoundAudioProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    // Vedi il commento esteso in PluginProcessor.h per il formato.
    // juce::XmlElement costruito a mano (non un ValueTree): il testo
    // incorporato va in un elemento di TESTO figlio (addTextElement), che
    // un ValueTree non sa rappresentare.
    const auto sessionText = buildSessionText();
    const auto linked = getLinkedCsdFile();
    const auto base = getBaseFolder();

    juce::XmlElement root (kStateRoot);

    if (linked != juce::File{})
    {
        const bool relative = linked.isAChildOf (base);
        root.setAttribute ("csd", relative ? linked.getRelativePathFrom (base) : linked.getFullPathName());

        // iOS: bookmark security-scoped del file (vedi SecurityScopedFile.h).
        {
            const juce::ScopedLock sl (sessionLock);
            if (fileBookmark.getSize() > 0 && bookmarkedFile == linked)
                root.setAttribute ("csdBookmark", fileBookmark.toBase64Encoding());
        }
        root.setAttribute ("csdIsRelative", relative ? 1 : 0);
    }
    else
    {
        root.setAttribute ("csd", "");
        root.setAttribute ("csdIsRelative", 0);
    }

    // Stato "•" al momento del salvataggio del progetto (vedi
    // setStateInformation): se la sessione aveva modifiche non scritte su
    // file, al ripristino si usera' la copia incorporata invece del disco.
    // baseline/fileModTime servono a far ripartire l'indicatore "•" e il
    // controllo "modificato da fuori" esattamente da dove erano. Con il
    // file mancante la baseline non ha senso (nessun file la rappresenta):
    // vuota, cosi' alla riapertura la sessione risulta comunque "•".
    {
        const bool dirty = isSessionDirty();
        const juce::ScopedLock sl (sessionLock);
        root.setAttribute ("dirty", dirty ? 1 : 0);
        root.setAttribute ("followCsdChannels", followCsdChannels.load() ? 1 : 0);
        root.setAttribute ("baseline", linkedFileMissing ? juce::String() : sessionBaselineHash);
        root.setAttribute ("fileModTime", juce::String (linkedFileModTimeAtLoad.toMilliseconds()));
    }

    auto* embedded = root.createNewChildElement (kStateEmbedded);
    embedded->addTextElement (sessionText);

    // Bozza dell'editor, SOLO se diversa dal codice in esecuzione (il caso
    // normale dopo un Apply non la scrive): al ripristino l'editor mostra
    // di nuovo il testo non applicato, con il bordo rosso su Apply.
    {
        const auto draft = getEditorDraft();
        if (draft != getCsdText())
            root.createNewChildElement (kStateDraft)->addTextElement (draft);
    }

    // VALORI correnti per nome canale, in unita' reali (non normalizzati):
    // cosi' un riordino degli slot nel .csd, o un cambio di range, non
    // sposta i valori su un parametro sbagliato. type: f/i/b/c = Float/
    // Int/Bool/Choice, per rimappare al pool giusto al ripristino.
    for (const auto p : captureParameterValuesTree())
    {
        auto* e = root.createNewChildElement (kStateParam);
        e->setAttribute ("channel", p.getProperty ("channel").toString());
        e->setAttribute ("type",    p.getProperty ("type").toString());
        e->setAttribute ("value",   (double) p.getProperty ("value"));
    }

    // Layout dell'editor (vedi editorViewState): non fa parte della sessione.
    if (const auto view = getEditorViewState(); view.isValid())
        if (auto viewXml = view.createXml())
            root.addChildElement (viewXml.release());

    copyXmlToBinary (root, destData);
}

void CsoundAudioProcessor::applyRestoredValues (const juce::XmlElement& pluginStateXml)
{
    // Valori salvati, per tipo + nome canale (vedi getStateInformation).
    std::map<juce::String, double> saved;
    for (auto* p : pluginStateXml.getChildWithTagNameIterator (kStateParam))
        saved[p->getStringAttribute ("type") + ":" + p->getStringAttribute ("channel")] = p->getDoubleAttribute ("value");

    pushParameterValues (saved, true);
}

void CsoundAudioProcessor::pushParameterValues (const std::map<juce::String, double>& saved, bool fallbackToDefault)
{
    auto find = [&saved] (const char* type, const juce::String& channel, double& out)
    {
        const auto it = saved.find (juce::String (type) + ":" + channel);
        if (it == saved.end())
            return false;
        out = it->second;
        return true;
    };

    auto push = [] (juce::RangedAudioParameter* param, float normalized)
    {
        if (param != nullptr)
            param->setValueNotifyingHost (juce::jlimit (0.0f, 1.0f, normalized));
    };

    // UNA sola notifica per parametro: valore salvato se c'e', altrimenti
    // (fallbackToDefault) il default dello slot - un parametro aggiunto al
    // file dopo il salvataggio del progetto riparte dal suo default. Senza
    // fallback (snapshot) i parametri non presenti restano come sono.
    for (int i = 0; i < numChannelParams; ++i)
    {
        const auto slot = getChannelParamSlot (i);
        if (slot.channelName.isEmpty())
            continue;
        double v = slot.defaultValue;
        if (! find ("f", slot.channelName, v) && ! fallbackToDefault)
            continue;
        push (apvts.getParameter (getChannelParamID (i)), normalizeChannelParam (slot, v));
    }

    for (int i = 0; i < numIntParams; ++i)
    {
        const auto slot = getIntParamSlot (i);
        if (slot.channelName.isEmpty())
            continue;
        double v = slot.defaultValue;
        if (! find ("i", slot.channelName, v) && ! fallbackToDefault)
            continue;
        push (apvts.getParameter (getIntParamID (i)), normalizeIntParam (slot, v));
    }

    for (int i = 0; i < numBoolParams; ++i)
    {
        const auto slot = getBoolParamSlot (i);
        if (slot.channelName.isEmpty())
            continue;
        double v = slot.startsOn() ? 1.0 : 0.0;
        if (! find ("b", slot.channelName, v) && ! fallbackToDefault)
            continue;
        push (apvts.getParameter (getBoolParamID (i)), v >= 0.5 ? 1.0f : 0.0f);
    }

    for (int i = 0; i < numChoiceParams; ++i)
    {
        const auto slot = getChoiceParamSlot (i);
        if (slot.channelName.isEmpty())
            continue;
        double v = slot.defaultIndex;
        if (! find ("c", slot.channelName, v) && ! fallbackToDefault)
            continue;
        push (apvts.getParameter (getChoiceParamID (i)),
              maxChoiceOptions > 1 ? (float) v / (float) (maxChoiceOptions - 1) : 0.0f);
    }
}

//==============================================================================
// Snapshot dei valori dei parametri - vedi il commento in PluginProcessor.h.
juce::ValueTree CsoundAudioProcessor::captureParameterValuesTree() const
{
    juce::ValueTree values ("SNAPSHOT");

    auto addParam = [&values] (const juce::String& channel, const char* type, double value)
    {
        juce::ValueTree p ("P");
        p.setProperty ("channel", channel, nullptr);
        p.setProperty ("type", type, nullptr);
        p.setProperty ("value", value, nullptr);
        values.appendChild (p, nullptr);
    };

    // VALORI correnti per nome canale, in unita' reali (non normalizzati):
    // cosi' un riordino degli slot nel .csd, o un cambio di range, non
    // sposta i valori su un parametro sbagliato. type: f/i/b/c = Float/
    // Int/Bool/Choice, per rimappare al pool giusto al ripristino.
    for (int i = 0; i < numChannelParams; ++i)
    {
        const auto slot = getChannelParamSlot (i);
        if (slot.channelName.isEmpty())
            continue;
        if (auto* raw = apvts.getRawParameterValue (getChannelParamID (i)))
            addParam (slot.channelName, "f", (double) denormalizeChannelParam (slot, raw->load()));
    }

    for (int i = 0; i < numIntParams; ++i)
    {
        const auto slot = getIntParamSlot (i);
        if (slot.channelName.isEmpty())
            continue;
        if (auto* raw = apvts.getRawParameterValue (getIntParamID (i)))
            addParam (slot.channelName, "i", (double) denormalizeIntParam (slot, raw->load() / (float) intHostRangeMax));
    }

    for (int i = 0; i < numBoolParams; ++i)
    {
        const auto slot = getBoolParamSlot (i);
        if (slot.channelName.isEmpty() || slot.momentary)
            continue;   // un Momentary non fa parte di uno snapshot: tornerebbe "premuto"
        if (auto* raw = apvts.getRawParameterValue (getBoolParamID (i)))
            addParam (slot.channelName, "b", raw->load() >= 0.5f ? 1.0 : 0.0);
    }

    for (int i = 0; i < numChoiceParams; ++i)
    {
        const auto slot = getChoiceParamSlot (i);
        if (slot.channelName.isEmpty())
            continue;
        if (auto* raw = apvts.getRawParameterValue (getChoiceParamID (i)))
            addParam (slot.channelName, "c", (double) juce::roundToInt (raw->load()));
    }

    return values;
}

void CsoundAudioProcessor::applyParameterValuesTree (const juce::ValueTree& values)
{
    std::map<juce::String, double> saved;
    for (const auto p : values)
        if (p.hasType ("P"))
            saved[p.getProperty ("type").toString() + ":" + p.getProperty ("channel").toString()] = (double) p.getProperty ("value");

    pushParameterValues (saved, false);
}

bool CsoundAudioProcessor::isChannelNameUsedElsewhere (const juce::String& name, int kind, int index) const
{
    if (name.isEmpty())
        return false;

    for (int i = 0; i < numChannelParams; ++i)
        if (! (kind == 0 && i == index) && getChannelParamSlot (i).channelName == name) return true;
    for (int i = 0; i < numIntParams; ++i)
        if (! (kind == 1 && i == index) && getIntParamSlot (i).channelName == name) return true;
    for (int i = 0; i < numBoolParams; ++i)
        if (! (kind == 2 && i == index) && getBoolParamSlot (i).channelName == name) return true;
    for (int i = 0; i < numChoiceParams; ++i)
        if (! (kind == 3 && i == index) && getChoiceParamSlot (i).channelName == name) return true;

    return false;
}

int CsoundAudioProcessor::getNumParameterSnapshots() const
{
    const juce::ScopedLock sl (parameterSnapshotsLock);
    return parameterSnapshots.getNumChildren();
}

juce::String CsoundAudioProcessor::getParameterSnapshotName (int index) const
{
    const juce::ScopedLock sl (parameterSnapshotsLock);
    return parameterSnapshots.getChild (index).getProperty ("name", "").toString();
}

juce::ValueTree CsoundAudioProcessor::getParameterSnapshotsTree() const
{
    const juce::ScopedLock sl (parameterSnapshotsLock);
    return parameterSnapshots.createCopy();
}

void CsoundAudioProcessor::setParameterSnapshotsTree (const juce::ValueTree& tree)
{
    const juce::ScopedLock sl (parameterSnapshotsLock);
    parameterSnapshots = tree.isValid() && tree.hasType ("SNAPSHOTS") ? tree.createCopy() : juce::ValueTree ("SNAPSHOTS");
}

juce::String CsoundAudioProcessor::makeUniqueSnapshotName (const juce::String& base) const
{
    const juce::ScopedLock sl (parameterSnapshotsLock);

    // Primo numero libero a partire da 1 (come dichiarato nel .h): prima si
    // partiva da "numero di snapshot + 1" e, con snapshot rinominati, si
    // saltavano numeri liberi ("Snapshot 1", "Loud" -> "Snapshot 3").
    for (int n = 1; ; ++n)
    {
        const auto candidate = base + " " + juce::String (n);
        bool taken = false;

        for (const auto snap : parameterSnapshots)
            if (snap.getProperty ("name").toString() == candidate)
                taken = true;

        if (! taken)
            return candidate;
    }
}

int CsoundAudioProcessor::addParameterSnapshot (const juce::String& name)
{
    auto snap = captureParameterValuesTree();
    snap.setProperty ("name", name.trim().isNotEmpty() ? name.trim() : makeUniqueSnapshotName(), nullptr);

    const juce::ScopedLock sl (parameterSnapshotsLock);
    parameterSnapshots.appendChild (snap, nullptr);
    return parameterSnapshots.getNumChildren() - 1;
}

void CsoundAudioProcessor::overwriteParameterSnapshot (int index)
{
    auto snap = captureParameterValuesTree();

    const juce::ScopedLock sl (parameterSnapshotsLock);
    auto old = parameterSnapshots.getChild (index);
    if (! old.isValid())
        return;

    snap.setProperty ("name", old.getProperty ("name"), nullptr);
    parameterSnapshots.removeChild (index, nullptr);
    parameterSnapshots.addChild (snap, index, nullptr);
}

void CsoundAudioProcessor::renameParameterSnapshot (int index, const juce::String& name)
{
    const juce::ScopedLock sl (parameterSnapshotsLock);
    auto snap = parameterSnapshots.getChild (index);
    if (snap.isValid() && name.trim().isNotEmpty())
        snap.setProperty ("name", name.trim(), nullptr);
}

void CsoundAudioProcessor::removeParameterSnapshot (int index)
{
    const juce::ScopedLock sl (parameterSnapshotsLock);
    if (juce::isPositiveAndBelow (index, parameterSnapshots.getNumChildren()))
        parameterSnapshots.removeChild (index, nullptr);
}

bool CsoundAudioProcessor::recallParameterSnapshot (int index)
{
    juce::ValueTree snap;
    {
        const juce::ScopedLock sl (parameterSnapshotsLock);
        snap = parameterSnapshots.getChild (index).createCopy();
    }

    if (! snap.isValid())
        return false;

    applyParameterValuesTree (snap);
    return true;
}

void CsoundAudioProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    auto xml = getXmlFromBinary (data, sizeInBytes);

    if (xml == nullptr)
        return;

    if (! xml->hasTagName (kStateRoot))
        return;

    // Layout dell'editor salvato con l'istanza (vedi editorViewState).
    if (auto* view = xml->getChildByName ("EDITOR_VIEW"))
        setEditorViewState (juce::ValueTree::fromXml (*view));

    // --- 1. Risolve il file collegato ---------------------------------
    const auto csdPath = xml->getStringAttribute ("csd");
    const bool isRelative = xml->getIntAttribute ("csdIsRelative", 1) != 0;
    followCsdChannels.store (xml->getIntAttribute ("followCsdChannels", 0) != 0);

    juce::File linked;
    if (csdPath.isNotEmpty())
        linked = isRelative ? getBaseFolder().getChildFile (csdPath) : juce::File (csdPath);

    // --- 2. Quale versione usare (MAI un dialogo qui) -------------------
    //   file presente e sessione pulita al salvataggio -> il file (la verita')
    //   file presente ma sessione "•" al salvataggio   -> copia incorporata
    //        + bozza: le modifiche non salvate su file non si perdono (BUG
    //        corretto: prima vinceva sempre il disco), "•" resta acceso
    //   file mancante                                  -> copia incorporata + barra
    //   nessun file collegato                          -> copia incorporata
    const bool dirtyAtSave = xml->getIntAttribute ("dirty", 0) != 0;

    // "Utilizzabile" = esiste E ha un contenuto (BUG corretto: un file vuoto
    // - sync interrotta, conflitto, troncamento - veniva "caricato" come
    // nulla, la sessione risultava collegata e salvata, e la copia
    // incorporata andava persa al salvataggio successivo del progetto). Un
    // file vuoto o illeggibile e' trattato come mancante: copia incorporata
    // + barra di avviso.
    // iOS: bookmark salvato -> accesso al file fuori dalla sandbox (e path
    // aggiornato se l'utente lo ha spostato).
    {
        juce::MemoryBlock bm;
        if (bm.fromBase64Encoding (xml->getStringAttribute ("csdBookmark")) && bm.getSize() > 0 && linked != juce::File{})
        {
            setFileBookmark (linked, bm);
            const auto access = accessFile (linked);

            if (access->active && access->resolvedFile != linked)
            {
                // Spostato/rinominato: da ora il path e' quello nuovo.
                juce::MemoryBlock current;
                {
                    const juce::ScopedLock sl (sessionLock);
                    current = fileBookmark;
                }
                setFileBookmark (access->resolvedFile, current);
                linked = access->resolvedFile;
            }
        }
    }

    juce::String diskText;
    bool linkedExists = false;
    if (linked != juce::File{})
    {
        const auto access = accessFile (linked);
        linkedExists = access->resolvedFile.existsAsFile();
    }
    if (linkedExists)
        diskText = readSessionFile (linked);

    const bool fileExists = diskText.trim().isNotEmpty();
    const bool useDisk    = fileExists && ! dirtyAtSave;

    juce::String textToLoad;

    if (useDisk)
        textToLoad = diskText;
    else if (auto* embedded = xml->getChildByName (kStateEmbedded))
        textToLoad = embedded->getAllSubText();

    // --- 3. Carica struttura + codice (SENZA reset ai default), poi i
    //        valori in un solo passaggio (vedi applyRestoredValues). -------
    if (textToLoad.isNotEmpty())
        loadSessionStructureAndCode (textToLoad);

    applyRestoredValues (*xml);

    // Bozza non applicata (solo con la copia incorporata: se si usa il
    // disco, il codice e' quello del file).
    if (! useDisk)
        if (auto* draft = xml->getChildByName (kStateDraft))
            setEditorDraft (draft->getAllSubText());

    if (useDisk)
    {
        juce::Time modTime;
        {
            const auto access = accessFile (linked);
            modTime = access->resolvedFile.getLastModificationTime();
        }
        {
            const juce::ScopedLock sl (sessionLock);
            linkedCsdFile = linked;
            linkedFileModTimeAtLoad = modTime;
            linkedFileMissing = false;
            restoredDirty = false;
        }

        updateSessionBaselineHash();

        // Punto 4: il file e' cambiato da quando il progetto e' stato salvato
        // (git pull, altro editor)? E' caricato comunque (il file e' la
        // verita'), ma lo si segnala con UNA riga in consolle - niente barre
        // ne' dialoghi.
        const auto savedBaseline = xml->getStringAttribute ("baseline");
        if (savedBaseline.isNotEmpty() && savedBaseline != getSessionBaselineHash())
            handleMessage ("--- " + linked.getFileName()
                           + " changed on disk since this project was saved: the disk version was loaded ---");
    }
    else
    {
        const juce::ScopedLock sl (sessionLock);
        linkedCsdFile = linked;
        linkedFileMissing = linked != juce::File{} && ! fileExists;
        // Solo "aveva modifiche non salvate su file": un file semplicemente
        // spostato con la sessione pulita NON deve far chiedere conferma a
        // Relocate... (prima chiedeva sempre, anche con contenuto identico).
        restoredDirty = dirtyAtSave;

        // Riparte da dove era: baseline del file e sua data di modifica al
        // momento del salvataggio del progetto (vedi getStateInformation).
        sessionBaselineHash = xml->getStringAttribute ("baseline");
        linkedFileModTimeAtLoad = juce::Time (xml->getStringAttribute ("fileModTime").getLargeIntValue());
    }

    // loadSessionFromText non ricompila da solo (e' usato anche da Load
    // CSD, dove e' l'editor a chiamare Apply): qui invece, come nel vecchio
    // setStateInformation, va schedulata la ricompilazione del testo
    // appena ripristinato.
    // Sessione sostituita dall'host: alla prossima apertura l'editor
    // ricarica il documento e azzera la cronologia (se e' gia' aperto lo fa
    // sessionStateRestored). E si fotografa lo stato "appena ripristinato"
    // per Relocate... (vedi getRestoredSessionHash).
    documentResyncRequested = true;
    {
        const auto hash = computeTextHash (buildSessionTextFor (getEditorDraft()));
        const juce::ScopedLock sl (sessionLock);
        restoredSessionHash = hash;
    }

    scheduleRecompileAfterRestore (getCsdText());

    // L'editor (se aperto) rilegge tutto e mostra l'eventuale avviso.
    // callAsync: setStateInformation puo' arrivare da un thread dell'host.
    juce::MessageManager::callAsync ([this, alive = aliveFlag]
    {
        if (! alive->load())
            return;

        listeners.call ([] (Listener& l) { l.sessionStateRestored(); });
    });
}

#include "CsoundCabbageHelpers.h"
#include "CsoundMonitorLayout.h"
using namespace cabbageImport;

bool CsoundAudioProcessor::saveSessionToFile (const juce::File& file, const juce::String& codeText)
{
    // Formato: vedi buildSessionTextFor() (codice in chiaro + <CsoundParams>
    // con la sola STRUTTURA). codeText e' il testo dell'editor (vedi il
    // commento nel .h), non necessariamente quello in esecuzione.
    const auto text = buildSessionTextFor (codeText);

    // lineEndings = "\n" ESPLICITO (BUG corretto): il default di
    // juce::File::replaceWithText e' "\r\n", che riscriveva il file con fine
    // riga diversi dal testo appena hashato - rileggendolo, l'hash non
    // coincideva mai e performSaveLinked chiedeva "modificato da fuori,
    // sovrascrivere?" a OGNI Save. Lettura simmetrica: readSessionFile().
    // Scrittura tramite juce::URL::createOutputStream() (stesso schema di
    // NP2 per i file scelti dal document picker): su iOS JUCE apre e chiude
    // l'accesso security-scoped intorno alla scrittura usando il bookmark
    // agganciato alla URL. NON File::replaceWithText: quella passa da un
    // TemporaryFile nella STESSA cartella e poi lo rinomina sopra il target,
    // ma l'accesso vale per il solo file, non per la sua cartella (iCloud
    // Drive, provider esterni) e il Save falliva. Lo stream di JUCE e' un
    // FileOutputStream in APPEND: va troncato prima di scrivere.
    // Fine riga "\n" come prima (vedi readSessionFile, simmetrica).
    {
        const auto normalised = text.replace ("\r\n", "\n").replace ("\r", "\n");
        auto url = makeFileURL (file);
        auto out = url.createOutputStream();

        if (out == nullptr)
        {
            handleMessage ("Save: could not open an output stream for " + url.toString (false));
            return false;
        }

        if (auto* fileOut = dynamic_cast<juce::FileOutputStream*> (out.get()))
        {
            if (! fileOut->openedOk())
            {
                handleMessage ("Save: cannot open for writing: " + fileOut->getFile().getFullPathName()
                               + " (" + fileOut->getStatus().getErrorMessage() + ")");
                return false;
            }

            fileOut->setPosition (0);
            fileOut->truncate();
        }

        if (! out->write (normalised.toRawUTF8(), normalised.getNumBytesAsUTF8()))
        {
            handleMessage ("Save: write failed on " + url.toString (false));
            return false;
        }

        out->flush();
        out.reset(); // chiude (e su iOS rilascia l'accesso) PRIMA di leggere data/hash
    }

    const auto access = accessFile (file);
    const auto& real = access->resolvedFile;

    const auto modTime = real.getLastModificationTime(); // appena scritto da noi

    // Nuovo file dentro la sandbox/App Group (nessun bookmark dal picker):
    // se ne crea uno comunque, cosi' la logica e' uniforme su iOS.
    {
        bool hasBookmark;
        {
            const juce::ScopedLock sl (sessionLock);
            hasBookmark = fileBookmark.getSize() > 0 && bookmarkedFile == file;
        }

        if (! hasBookmark)
        {
            const auto bm = SecurityScopedFile::makeBookmark (real);
            if (bm.getSize() > 0)
                setFileBookmark (file, bm);
        }
    }

    const auto hash = computeTextHash (text);
    const juce::ScopedLock sl (sessionLock);
    linkedCsdFile = file;
    linkedFileModTimeAtLoad = modTime;
    sessionBaselineHash = hash; // appena scritto: sessione e file coincidono
    linkedFileMissing = false;
    restoredDirty = false;
    return true;
}

void CsoundAudioProcessor::resetAllParameterSlots()
{
    for (int i = 0; i < numChannelParams; ++i)
        setChannelParamSlot (i, ChannelParamSlot{});
    for (int i = 0; i < numIntParams; ++i)
        setIntParamSlot (i, IntParamSlot{});
    for (int i = 0; i < numBoolParams; ++i)
        setBoolParamSlot (i, BoolParamSlot{});
    for (int i = 0; i < numChoiceParams; ++i)
        setChoiceParamSlot (i, ChoiceParamSlot{});

    // Anche gli snapshot dei valori: appartengono alla sessione che se ne va.
    setParameterSnapshotsTree ({});
}

bool CsoundAudioProcessor::loadSessionFromFile (const juce::File& file)
{
    const auto fullText = readSessionFile (file);

    if (fullText.isEmpty() || ! loadSessionFromText (fullText))
        return false;

    juce::Time modTime;
    {
        const auto access = accessFile (file);
        modTime = access->resolvedFile.getLastModificationTime();

        bool hasBookmark;
        {
            const juce::ScopedLock sl (sessionLock);
            hasBookmark = fileBookmark.getSize() > 0 && bookmarkedFile == file;
        }

        if (! hasBookmark)
        {
            const auto bm = SecurityScopedFile::makeBookmark (access->resolvedFile);
            if (bm.getSize() > 0)
                setFileBookmark (file, bm);
        }
    }

    // Collega la sessione al file appena letto: da ora "Save" sovrascrive
    // questo file (vedi CsoundAudioProcessorEditor::performSaveLinked) e
    // lo stato del progetto ne salva il path.
    {
        const juce::ScopedLock sl (sessionLock);
        linkedCsdFile = file;
        linkedFileModTimeAtLoad = modTime;
        linkedFileMissing = false;
        restoredDirty = false;
    }

    updateSessionBaselineHash();
    return true;
}

bool CsoundAudioProcessor::loadSessionFromText (const juce::String& fullText)
{
    if (! loadSessionStructureAndCode (fullText))
        return false;

    // Struttura nuova -> valori ai default (vedi resetParameterValuesToDefaults).
    resetParameterValuesToDefaults();
    return true;
}

bool CsoundAudioProcessor::loadSessionStructureAndCode (const juce::String& fullText)
{
    if (fullText.isEmpty())
        return false;

    // Ripulisce SEMPRE la mappatura dei parametri prima di qualunque altra
    // cosa, qualunque sia il formato del file che segue - vedi il commento
    // su resetAllParameterSlots() in PluginProcessor.h sul perche'.
    resetAllParameterSlots();

    const auto tagStart = fullText.indexOf (kParamsTagOpen);

    if (tagStart < 0)
    {
        // Nessun tag d'appendice: e' un .csd "normale", magari scritto a
        // mano o esportato da un'altra sessione - carichiamo comunque il
        // codice (molto meglio che fallire del tutto).
        setCsdCodeFromFullText (fullText);

        // Se contiene un <Cabbage>, non e' mai stato salvato da questo
        // plugin ma e' probabilmente un .csd Cabbage scritto a mano/da
        // un'altra app: proviamo a dedurre il mapping dei parametri dai
        // widget, invece di lasciare INVARIATO (o vuoto) quello attuale -
        // vedi importCabbageParameters in PluginProcessor.h. Se non c'e'
        // un <Cabbage>, si prova con un pannello di CsoundQt (<bsbPanel>) -
        // vedi importCsoundQtParameters.
        if (! importCabbageParameters (fullText))
            importCsoundQtParameters (fullText);
        return true;
    }

    // Il codice Csound e' tutto cio' che precede il tag: resta la fonte di
    // verita' per cosa suona, anche se il tag dopo fosse incoerente o
    // qualcuno avesse modificato il codice a mano senza toccarlo.
    const auto codeText = fullText.substring (0, tagStart).trimEnd();

    const auto innerStart = tagStart + kParamsTagOpen.length();
    const auto tagEnd = fullText.indexOf (innerStart, kParamsTagClose);

    if (tagEnd < 0)
    {
        // Tag apertura presente ma non la chiusura (file troncato/
        // corrotto): carichiamo almeno il codice.
        setCsdCodeFromFullText (codeText);
        return true;
    }

    const auto xmlText = fullText.substring (innerStart, tagEnd).trim();

    if (auto xml = juce::XmlDocument::parse (xmlText))
    {
        auto state = juce::ValueTree::fromXml (*xml);

        if (state.isValid())
        {
            restoreStateFromTree (state, codeText);
            return true;
        }
    }

    // XML d'appendice malformato: ancora meglio caricare il codice da solo
    // che fallire l'intero caricamento.
    setCsdCodeFromFullText (codeText);
    return true;
}

void CsoundAudioProcessor::initializeSession (bool useTemplate)
{
    // Stesso ordine di loadSessionFromFile sopra: azzera SEMPRE la
    // mappatura prima di toccare il codice, incondizionatamente.
    // useTemplate = true ("Init Session Template"): il template
    // (defaultCsdText) porta con se' un blocco <apeCsoundParams> (Delay,
    // Feedback, Wave): lo stesso percorso di Load, cosi' i parametri del
    // template vengono creati e portati ai loro default.
    // useTemplate = false ("Init Session Clear"): scheletro .csd vuoto,
    // nessun parametro. (loadSessionStructureAndCode azzera gia' gli slot.)
    const auto text = useTemplate ? defaultCsdText() : emptyCsdText();

    if (! loadSessionStructureAndCode (text))
    {
        resetAllParameterSlots();
        setCsdCodeFromFullText (text);
    }

    resetParameterValuesToDefaults();

    // Sessione nuova = NON collegata a nessun file: il prossimo "Save" si
    // comporta come "Save As" (vedi performSaveLinked nell'editor).
    unlinkSession();
    updateSessionBaselineHash();
}

bool CsoundAudioProcessor::importCsoundQtParameters (const juce::String& csdText)
{
    // Vedi il commento sulla dichiarazione in PluginProcessor.h per la
    // tabella completa widget -> parametro.
    const auto panelStart = csdText.indexOf ("<bsbPanel");
    if (panelStart < 0)
        return false;

    static const juce::String kPanelClose = "</bsbPanel>";
    const auto panelEnd = csdText.indexOf (panelStart, kPanelClose);
    if (panelEnd < 0)
        return false;

    // CsoundQt scrive il pannello con QXmlStreamWriter: e' XML valido, si
    // usa il parser di JUCE invece di regex riga per riga come per Cabbage.
    const auto panelText = csdText.substring (panelStart, panelEnd + kPanelClose.length());
    auto panel = juce::XmlDocument::parse (panelText);

    if (panel == nullptr)
    {
        if (! quietImportMessages) handleMessage ("--- CsoundQt import: <bsbPanel> found but it is not valid XML - no parameters mapped ---");
        return false;
    }

    // Un nuovo import RIMPIAZZA la mappatura precedente (stessa regola di
    // importCabbageParameters).
    for (int i = 0; i < numChannelParams; ++i)
        setChannelParamSlot (i, ChannelParamSlot{});
    for (int i = 0; i < numBoolParams; ++i)
        setBoolParamSlot (i, BoolParamSlot{});
    for (int i = 0; i < numChoiceParams; ++i)
        setChoiceParamSlot (i, ChoiceParamSlot{});

    int floatIndex = 0, boolIndex = 0, choiceIndex = 0;
    int skippedFloat = 0, skippedBool = 0, skippedChoice = 0, skippedDuplicate = 0;
    int limitedRanges = 0;
    std::set<juce::String> usedChannels;

    auto text = [] (const juce::XmlElement& obj, const char* tag)
    {
        return obj.getChildElementAllSubText (tag, {}).trim();
    };

    auto number = [&text] (const juce::XmlElement& obj, const char* tag, double fallback)
    {
        const auto t = text (obj, tag);
        return t.isEmpty() ? fallback : t.getDoubleValue();
    };

    // true se il canale e' nuovo (e lo prenota), false se va saltato.
    auto claim = [&usedChannels, &skippedDuplicate] (const juce::String& channel)
    {
        if (channel.isEmpty())
            return false;
        if (! usedChannels.insert (channel).second)
        {
            ++skippedDuplicate;
            return false;
        }
        return true;
    };

    auto addFloat = [this, &floatIndex, &skippedFloat] (const juce::String& channel,
                                                       double minV, double maxV, double defV, double step,
                                                       bool exponential = false)
    {
        if (floatIndex >= numChannelParams)
        {
            ++skippedFloat;
            return;
        }

        if (maxV < minV)
            std::swap (minV, maxV);   // come fa CsoundQt stesso (QuteSlider/QuteKnob)

        ChannelParamSlot slot;
        slot.channelName  = channel;
        slot.minValue     = (float) minV;
        slot.maxValue     = (float) maxV;
        slot.defaultValue = (float) juce::jlimit (minV, maxV, defV);
        slot.skew         = 1.0f;
        slot.increment    = (float) (step > 0.0 ? step : 0.001);

        // <mode>exp</mode> di slider/knob: CsoundQt mappa la corsa in modo
        // esponenziale (il centro corsa vale sqrt(min*max), possibile solo
        // con estremi positivi). Lo skew di JUCE/Cabbage non e' la stessa
        // curva, ma con lo skew "dal punto medio" (stessa formula di
        // juce::Slider::setSkewFactorFromMidPoint) il centro coincide.
        if (exponential && minV > 0.0 && maxV > minV)
        {
            const double mid = std::sqrt (minV * maxV);
            slot.skew = (float) (std::log (0.5) / std::log ((mid - minV) / (maxV - minV)));
        }

        setChannelParamSlot (floatIndex++, slot);
    };

    // Checkbox e bottoni "value": in CsoundQt mandano pressedValue (default
    // 1) quando attivi e 0 altrimenti. Con pressedValue 1 e' un Bool; con
    // un altro valore serve un Float a due posizioni {0, pressedValue}.
    auto addSwitch = [this, &boolIndex, &skippedBool, &addFloat] (const juce::String& channel,
                                                                  bool on, double pressedValue,
                                                                  bool momentary = false)
    {
        if (! juce::approximatelyEqual (pressedValue, 1.0) && ! juce::approximatelyEqual (pressedValue, 0.0))
        {
            addFloat (channel, juce::jmin (0.0, pressedValue), juce::jmax (0.0, pressedValue),
                      on ? pressedValue : 0.0, std::abs (pressedValue));
            return;
        }

        if (boolIndex >= numBoolParams)
        {
            ++skippedBool;
            return;
        }

        BoolParamSlot slot;
        slot.channelName  = channel;
        slot.defaultValue = on;
        slot.momentary    = momentary;
        setBoolParamSlot (boolIndex++, slot);
    };

    // Bottoni "event": lo strumento che manda le loro righe di score (vedi
    // csoundEventButtonsInstrument), aggiunto al codice in fondo.
    std::vector<cabbageImport::EventButton> eventButtons;

    // Ricorsivo: i bsbObject sono figli diretti di <bsbPanel>, ma cercarli a
    // qualunque profondita' non costa nulla e regge eventuali raggruppamenti.
    std::function<void (const juce::XmlElement&)> visit = [&] (const juce::XmlElement& parent)
    {
        for (auto* obj : parent.getChildIterator())
        {
            if (! obj->hasTagName ("bsbObject"))
            {
                visit (*obj);
                continue;
            }

            const auto type    = obj->getStringAttribute ("type");
            const auto channel = text (*obj, "objectName");

            if (type == "BSBVSlider" || type == "BSBHSlider" || type == "BSBSlider" || type == "BSBKnob")
            {
                if (claim (channel))
                {
                    // resolution: -1 (slider, "nessuna") o 0.01 (knob);
                    // knob in integerMode -> passo 1.
                    double step = number (*obj, "resolution", -1.0);

                    if (type == "BSBKnob" && text (*obj, "integerMode") == "true")
                        step = 1.0;

                    addFloat (channel, number (*obj, "minimum", 0.0), number (*obj, "maximum", 1.0),
                              number (*obj, "value", 0.0), step > 0.0 ? step : 0.001,
                              text (*obj, "mode") == "exp");
                }
            }
            else if (type == "BSBSpinBox" || type == "BSBScrollNumber")
            {
                if (claim (channel))
                {
                    // Range limitato (richiesta esplicita): CsoundQt di
                    // default scrive +-1e12 / +-999999999999 per "nessun
                    // limite", che come slider DAW sarebbe inutilizzabile (e
                    // lo step perderebbe precisione in float). Ogni estremo
                    // oltre kNumberBoxRangeLimit viene riportato al limite;
                    // il default resta sempre dentro il range risultante.
                    constexpr double kNumberBoxRangeLimit = 10000.0;

                    double minV = number (*obj, "minimum", 0.0);
                    double maxV = number (*obj, "maximum", 1.0);
                    const double defV = number (*obj, "value", 0.0);

                    if (maxV < minV)
                        std::swap (minV, maxV);

                    if (std::abs (minV) > kNumberBoxRangeLimit || std::abs (maxV) > kNumberBoxRangeLimit)
                    {
                        ++limitedRanges;
                        minV = juce::jlimit (-kNumberBoxRangeLimit, kNumberBoxRangeLimit, minV);
                        maxV = juce::jlimit (-kNumberBoxRangeLimit, kNumberBoxRangeLimit, maxV);
                        minV = juce::jmin (minV, defV);   // mai tagliare fuori il default
                        maxV = juce::jmax (maxV, defV);

                        if (maxV <= minV)                 // entrambi gli estremi dallo stesso lato
                        {
                            minV = defV - kNumberBoxRangeLimit;
                            maxV = defV + kNumberBoxRangeLimit;
                        }
                    }

                    addFloat (channel, minV, maxV, defV, number (*obj, "resolution", 0.001));
                }
            }
            else if (type == "BSBController")
            {
                if (claim (channel))
                    addFloat (channel, number (*obj, "xMin", 0.0), number (*obj, "xMax", 1.0),
                              number (*obj, "xValue", 0.0), 0.001);

                const auto channel2 = text (*obj, "objectName2");
                if (claim (channel2))
                    addFloat (channel2, number (*obj, "yMin", 0.0), number (*obj, "yMax", 1.0),
                              number (*obj, "yValue", 0.0), 0.001);
            }
            else if (type == "BSBCheckBox")
            {
                if (claim (channel))
                    addSwitch (channel, text (*obj, "selected") == "true", number (*obj, "pressedValue", 1.0));
            }
            else if (type == "BSBButton")
            {
                // Vedi QuteButton (CsoundQt): <latch> e' la MODALITA'
                // (interruttore se true), <latched> lo stato attuale.
                // "value"/"pictvalue" scrivono pressedValue sul canale,
                // "event"/"pictevent" mandano <eventLine>, "pict" e' solo
                // un'immagine. I canali riservati "_Browse*"/"_Play"...
                // sono azioni di CsoundQt: nessun parametro.
                const auto buttonType = text (*obj, "type");
                const bool latch = text (*obj, "latch") == "true";

                // "value": latch = Toggle (INIT dallo stato salvato),
                // altrimenti Momentary.
                if ((buttonType == "value" || buttonType == "pictvalue")
                     && ! channel.startsWith ("_") && claim (channel))
                {
                    addSwitch (channel, latch && text (*obj, "latched") == "true",
                               number (*obj, "pressedValue", 1.0), ! latch);
                }
                // "event": Button con la riga come EVENT ON. Durata negativa
                // (nota tenuta): EVENT OFF = la stessa riga con lo strumento
                // negativo, al rilascio (Momentary) o allo spegnimento
                // (latch -> Toggle) - come fa CsoundQt.
                else if ((buttonType == "event" || buttonType == "pictevent")
                          && text (*obj, "eventLine").isNotEmpty() && boolIndex < numBoolParams)
                {
                    // Nome: il testo del bottone ("Note"), poi objectName
                    // (spesso generato, "b3682"), poi Event1, Event2...
                    auto name = cabbageImport::channelNameFromLabel (text (*obj, "text"));
                    if (name.isEmpty() || usedChannels.count (name) > 0)
                        name = channel.startsWith ("_") ? juce::String() : channel;
                    if (name.isEmpty() || usedChannels.count (name) > 0)
                    {
                        int n = 1;
                        do name = "Event" + juce::String (n++); while (usedChannels.count (name) > 0);
                    }
                    usedChannels.insert (name);
                    const int slotIndex = boolIndex;
                    addSwitch (name, false, 1.0, ! latch);
                    if (slotIndex < boolIndex)   // creato davvero
                    {
                        auto s = getBoolParamSlot (slotIndex);
                        s.eventLine = text (*obj, "eventLine");
                        s.eventOffLine = cabbageImport::csoundQtTurnOffLine (s.eventLine);
                        setBoolParamSlot (slotIndex, s);
                        eventButtons.push_back ({ name, s.eventLine, s.eventOffLine });
                    }
                }
            }
            else if (type == "BSBDropdown")
            {
                if (! claim (channel))
                    continue;

                if (choiceIndex >= numChoiceParams)
                {
                    ++skippedChoice;
                    continue;
                }

                ChoiceParamSlot slot;
                slot.channelName = channel;

                if (auto* list = obj->getChildByName ("bsbDropdownItemList"))
                    for (auto* item : list->getChildWithTagNameIterator ("bsbDropdownItem"))
                        if (slot.optionLabels.size() < maxChoiceOptions)
                            slot.optionLabels.add (item->getChildElementAllSubText ("name", {}).trim());

                slot.defaultIndex = juce::jlimit (0, juce::jmax (0, slot.optionLabels.size() - 1),
                                                  text (*obj, "selectedIndex").getIntValue());
                setChoiceParamSlot (choiceIndex++, slot);
            }
            // Altri tipi (BSBLabel, BSBDisplay, BSBLineEdit, BSBGraph,
            // BSBScope, BSBConsole...): nessun parametro.
        }
    };

    visit (*panel);

    // Bottoni "event": Toggle Momentary con la loro riga EVENT (nessuna
    // modifica al codice).
    if (! eventButtons.empty() && ! quietImportMessages)
        handleMessage ("--- CsoundQt import: " + juce::String ((int) eventButtons.size())
                       + " event button(s) became Momentary buttons with their EVENT line ---");

    juce::String summary;
    summary << "--- CsoundQt import: " << floatIndex << " float, " << boolIndex << " bool, "
            << choiceIndex << " choice parameters mapped";

    if (skippedFloat > 0)
        summary << " (" << skippedFloat << " float widget(s) skipped: over the limit of " << numChannelParams << ")";
    if (skippedBool > 0)
        summary << " (" << skippedBool << " checkbox(es) skipped: over the limit of " << numBoolParams << ")";
    if (skippedChoice > 0)
        summary << " (" << skippedChoice << " menu(s) skipped: over the limit of " << numChoiceParams << ")";
    if (skippedDuplicate > 0)
        summary << " - " << skippedDuplicate << " widget(s) skipped: channel name already used";
    if (limitedRanges > 0)
        summary << " - " << limitedRanges << " spin box/scroll number range(s) limited to +/-10000";

    summary << " ---";
    if (! quietImportMessages) handleMessage (summary);
    return true;
}

bool CsoundAudioProcessor::importCabbageParameters (const juce::String& csdText)
{
    static const juce::String kCabbageOpen  = "<Cabbage>";
    static const juce::String kCabbageClose = "</Cabbage>";

    const auto sectionStart = csdText.indexOf (kCabbageOpen);

    if (sectionStart < 0)
        return false;

    const auto innerStart = sectionStart + kCabbageOpen.length();
    const auto sectionEnd = csdText.indexOf (innerStart, kCabbageClose);
    const auto cabbageSection = sectionEnd < 0 ? csdText.substring (innerStart)
                                                 : csdText.substring (innerStart, sectionEnd);

    // Un nuovo import RIMPIAZZA la mappatura precedente (non la somma):
    // gli indici assegnati qui sotto partono da zero, quindi senza questo
    // reset uno slot scritto da una sessione precedente ma non toccato da
    // questo file resterebbe incollato alla mappatura vecchia.
    for (int i = 0; i < numChannelParams; ++i)
        setChannelParamSlot (i, ChannelParamSlot{});
    for (int i = 0; i < numBoolParams; ++i)
        setBoolParamSlot (i, BoolParamSlot{});
    for (int i = 0; i < numChoiceParams; ++i)
        setChoiceParamSlot (i, ChoiceParamSlot{});

    int channelIndex = 0, boolIndex = 0, choiceIndex = 0;
    int skippedFloat = 0, skippedBool = 0, skippedChoice = 0, skippedListbox = 0;

    // setChannelParamSlot/setBoolParamSlot/setChoiceParamSlot aggiornano SOLO
    // i metadata dello slot (vedi il commento su ChannelParamSlot in
    // PluginProcessor.h: il parametro apvts resta sempre dov'era, i VALORI
    // sono affidati all'automazione host) - per questo, dopo un normale
    // rename/modifica range dal pannello Parametri, lo slider NON si sposta.
    // Qui invece e' un IMPORT di un file nuovo: non c'e' nessuna automazione
    // precedente da preservare, quindi il valore attuale del parametro va
    // spinto esplicitamente al suo nuovo default appena importato, altrimenti
    // resta a quello con cui l'host l'aveva istanziato (es. 0) e la UI
    // (slider della tab Generic Editor, agganciato al VALORE del parametro,
    // non al suo default) continua a mostrare quello vecchio anche se lo
    // slot e' stato importato bene - esattamente il problema segnalato.
    // getDefaultValue() di ciascun HostParameter legge gia' lo slot
    // CORRENTE (appena scritto dalla setXxxParamSlot qui sopra), quindi
    // basta richiederlo e rispedirlo come valore attuale - nessuna
    // duplicazione delle formule di normalizzazione.
    auto pushDefaultToHost = [this] (const juce::String& paramID)
    {
        if (auto* param = apvts.getParameter (paramID))
            param->setValueNotifyingHost (param->getDefaultValue());
    };

    // Overflow di un tipo (es. 74 checkbox/button per 64 slot Bool): i
    // widget il cui canale il codice NON legge mai con chnget (indicatori
    // GUI: LED, meter, "Act1..16" di un sequencer) vengono scartati per
    // primi, cosi' i bottoni che contano (Play, Stop...) entrano. Solo in
    // caso di overflow: senza, tutto viene importato come prima (canali
    // letti via sprintf/variabile non sono riconoscibili dal testo).
    std::set<juce::String> dropAsIndicator;
    {
        const auto orchestra = csdText.fromFirstOccurrenceOf ("<CsInstruments>", false, false)
                                      .upToFirstOccurrenceOf ("</CsInstruments>", false, false);
        auto isReadByCode = [&orchestra] (const juce::String& channel)
        {
            // chnget "Name" / chnget:k("Name") / chngetk "Name" ...
            const auto quoted = "\"" + channel + "\"";
            for (int at = orchestra.indexOf (quoted); at >= 0; at = orchestra.indexOf (at + 1, quoted))
            {
                const int lineStart = orchestra.substring (0, at).lastIndexOfChar ('\n') + 1;   // -1 + 1 = 0 se prima riga
                if (orchestra.substring (lineStart, at).contains ("chnget"))
                    return true;
            }
            return false;
        };

        std::vector<juce::String> boolWidgets, floatWidgets, choiceWidgets; // canali nell'ordine del file
        for (auto line : juce::StringArray::fromLines (cabbageSection))
        {
            const auto identifier = cabbageLeadingIdentifier (line);
            juce::String ch, a, b;
            if (identifier.isEmpty())
                continue;
            if (identifier == "xypad")
            {
                if (cabbageMatchChannelPair (line, a, b)) { floatWidgets.push_back (a); floatWidgets.push_back (b); }
                continue;
            }
            if (! cabbageMatchSingleChannel (line, ch) || ch.isEmpty())
                continue;
            if (identifier == "checkbox" || identifier == "button")
                boolWidgets.push_back (ch);
            else if (identifier == "combobox")
                choiceWidgets.push_back (ch);
            else if (identifier == "hslider" || identifier == "vslider" || identifier == "rslider" || identifier == "nslider"
                     || identifier == "encoder")
                floatWidgets.push_back (ch);
            else if (identifier == "vrange" || identifier == "hrange")
            {
                floatWidgets.push_back (ch);
                floatWidgets.push_back (ch + "#2");   // due slot
            }
        }

        auto dropIndicatorsIfOverflow = [&] (const std::vector<juce::String>& widgets, int limit)
        {
            std::set<juce::String> unique (widgets.begin(), widgets.end());
            int excess = (int) unique.size() - limit;
            // Dall'ultimo verso il primo: a parita' restano i primi del file.
            for (auto it = widgets.rbegin(); it != widgets.rend() && excess > 0; ++it)
            {
                if (it->endsWith ("#2") || dropAsIndicator.count (*it) > 0)
                    continue;
                if (! isReadByCode (*it))
                {
                    dropAsIndicator.insert (*it);
                    --excess;
                }
            }
        };
        dropIndicatorsIfOverflow (boolWidgets,   numBoolParams);
        dropIndicatorsIfOverflow (floatWidgets,  numChannelParams);
        dropIndicatorsIfOverflow (choiceWidgets, numChoiceParams);
    }
    int skippedIndicator = 0;

    for (auto line : juce::StringArray::fromLines (cabbageSection))
    {
        const auto identifier = cabbageLeadingIdentifier (line);

        {
            juce::String ch;
            if (identifier.isNotEmpty() && cabbageMatchSingleChannel (line, ch) && dropAsIndicator.count (ch) > 0)
            {
                ++skippedIndicator;
                continue;
            }
        }

        if (identifier.isEmpty())
            continue;

        if (identifier == "hslider" || identifier == "vslider"
            || identifier == "rslider" || identifier == "nslider")
        {
            juce::String channelName;
            juce::String rangeContents;

            if (! cabbageMatchSingleChannel (line, channelName) || channelName.isEmpty())
                continue;

            double values[5] = { 0.0, 1.0, 0.0, 1.0, 0.001 };
            double unusedDefaultB = 0.0;

            if (cabbageMatchRangeContents (line, rangeContents))
                cabbageParseFiveFieldRange (rangeContents, values, unusedDefaultB);

            if (channelIndex >= numChannelParams)
            {
                ++skippedFloat;
                continue;
            }

            ChannelParamSlot slot;
            slot.channelName  = channelName;
            slot.minValue     = (float) values[0];
            slot.maxValue     = (float) values[1];
            slot.defaultValue = (float) values[2];
            slot.skew         = (float) values[3];
            slot.increment    = (float) values[4];
            setChannelParamSlot (channelIndex, slot);
            pushDefaultToHost (getChannelParamID (channelIndex));
            ++channelIndex;
        }
        else if (identifier == "vrange" || identifier == "hrange")
        {
            juce::String channelA, channelB, rangeContents;

            if (! cabbageMatchChannelPair (line, channelA, channelB))
                continue;

            double values[5] = { 0.0, 1.0, 0.0, 1.0, 0.001 };
            double defaultB = 0.0;

            if (cabbageMatchRangeContents (line, rangeContents))
                cabbageParseFiveFieldRange (rangeContents, values, defaultB);
            else
                defaultB = values[2];

            if (channelA.isNotEmpty())
            {
                if (channelIndex >= numChannelParams)
                {
                    ++skippedFloat;
                }
                else
                {
                    ChannelParamSlot slot;
                    slot.channelName  = channelA;
                    slot.minValue     = (float) values[0];
                    slot.maxValue     = (float) values[1];
                    slot.defaultValue = (float) values[2];
                    slot.skew         = (float) values[3];
                    slot.increment    = (float) values[4];
                    setChannelParamSlot (channelIndex, slot);
                    pushDefaultToHost (getChannelParamID (channelIndex));
                    ++channelIndex;
                }
            }

            if (channelB.isNotEmpty())
            {
                if (channelIndex >= numChannelParams)
                {
                    ++skippedFloat;
                }
                else
                {
                    ChannelParamSlot slot;
                    slot.channelName  = channelB;
                    slot.minValue     = (float) values[0];
                    slot.maxValue     = (float) values[1];
                    slot.defaultValue = (float) defaultB;
                    slot.skew         = (float) values[3];
                    slot.increment    = (float) values[4];
                    setChannelParamSlot (channelIndex, slot);
                    pushDefaultToHost (getChannelParamID (channelIndex));
                    ++channelIndex;
                }
            }
        }
        else if (identifier == "xypad")
        {
            // channel("xChan", "yChan") identico a vrange/hrange (vedi
            // cabbageMatchChannelPair sopra) - 2 slot Float, uno per asse.
            // A differenza di vrange/hrange pero' ogni asse ha il proprio
            // range INDIPENDENTE (rangeX/rangeY separati, non un'unica
            // range() con la sintassi "defaultA:defaultB"), e skew/increment
            // non sono affatto esposti da questo widget in Cabbage - fissi
            // a 1.0/0.001 per entrambi gli assi, richiesto esplicitamente.
            juce::String channelA, channelB, rangeXContents, rangeYContents;

            if (! cabbageMatchChannelPair (line, channelA, channelB))
                continue;

            constexpr float xyPadSkew = 1.0f;
            constexpr float xyPadIncrement = 0.001f;

            double valuesX[3] = { 0.0, 1.0, 0.0 };
            double valuesY[3] = { 0.0, 1.0, 0.0 };

            if (cabbageMatchRangeXContents (line, rangeXContents))
                cabbageParseThreeFieldRange (rangeXContents, valuesX);

            if (cabbageMatchRangeYContents (line, rangeYContents))
                cabbageParseThreeFieldRange (rangeYContents, valuesY);

            if (channelA.isNotEmpty())
            {
                if (channelIndex >= numChannelParams)
                {
                    ++skippedFloat;
                }
                else
                {
                    ChannelParamSlot slot;
                    slot.channelName  = channelA;
                    slot.minValue     = (float) valuesX[0];
                    slot.maxValue     = (float) valuesX[1];
                    slot.defaultValue = (float) valuesX[2];
                    slot.skew         = xyPadSkew;
                    slot.increment    = xyPadIncrement;
                    setChannelParamSlot (channelIndex, slot);
                    pushDefaultToHost (getChannelParamID (channelIndex));
                    ++channelIndex;
                }
            }

            if (channelB.isNotEmpty())
            {
                if (channelIndex >= numChannelParams)
                {
                    ++skippedFloat;
                }
                else
                {
                    ChannelParamSlot slot;
                    slot.channelName  = channelB;
                    slot.minValue     = (float) valuesY[0];
                    slot.maxValue     = (float) valuesY[1];
                    slot.defaultValue = (float) valuesY[2];
                    slot.skew         = xyPadSkew;
                    slot.increment    = xyPadIncrement;
                    setChannelParamSlot (channelIndex, slot);
                    pushDefaultToHost (getChannelParamID (channelIndex));
                    ++channelIndex;
                }
            }
        }
        else if (identifier == "encoder")
        {
            // Endless encoder: 1 slot Float, channel("nome") identico a
            // hslider/ecc. (cabbageMatchSingleChannel), ma min/max NON
            // vengono da range(...) - questo widget li espone come due
            // proprieta' separate, min(...) e max(...) - e il default non
            // e' affatto esposto in Cabbage per questo widget: assunto
            // uguale a min (nessuna indicazione migliore disponibile).
            // Skew/increment fissi a 1.0/0.001, come xypad sopra.
            juce::String channelName;

            if (! cabbageMatchSingleChannel (line, channelName) || channelName.isEmpty())
                continue;

            if (channelIndex >= numChannelParams)
            {
                ++skippedFloat;
                continue;
            }

            double minValue = 0.0, maxValue = 1.0;
            cabbageMatchMinNumber (line, minValue);
            cabbageMatchMaxNumber (line, maxValue);

            ChannelParamSlot slot;
            slot.channelName  = channelName;
            slot.minValue     = (float) minValue;
            slot.maxValue     = (float) maxValue;
            slot.defaultValue = (float) minValue;
            slot.skew         = 1.0f;
            slot.increment    = 0.001f;
            setChannelParamSlot (channelIndex, slot);
            pushDefaultToHost (getChannelParamID (channelIndex));
            ++channelIndex;
        }
        else if (identifier == "checkbox" || identifier == "button")
        {
            // button: in Cabbage e' un toggle (latched(1), il default) o un
            // pulsante momentaneo (latched(0)); qui e' sempre un Bool - il
            // codice legge comunque 0/1 dal canale. Prima i button NON
            // venivano importati: Play/Stop/Live/Rec di molti esempi
            // restavano a 0 e la patch sembrava muta.
            juce::String channelName;

            if (! cabbageMatchSingleChannel (line, channelName) || channelName.isEmpty())
                continue;

            if (boolIndex >= numBoolParams)
            {
                ++skippedBool;
                continue;
            }

            double value = 0.0;
            cabbageMatchValueNumber (line, value);

            // button latched(0): momentaneo (1 premuto, 0 al rilascio).
            bool latched = true;
            const bool momentary = identifier == "button" && cabbageMatchLatched (line, latched) && ! latched;

            BoolParamSlot slot;
            slot.channelName  = channelName;
            slot.momentary    = momentary;
            slot.defaultValue = ! juce::approximatelyEqual (value, 0.0);
            setBoolParamSlot (boolIndex, slot);
            pushDefaultToHost (getBoolParamID (boolIndex));
            ++boolIndex;
        }
        else if (identifier == "combobox")
        {
            juce::String channelName;

            if (! cabbageMatchSingleChannel (line, channelName) || channelName.isEmpty())
                continue;

            if (choiceIndex >= numChoiceParams)
            {
                ++skippedChoice;
                continue;
            }

            juce::StringArray items;
            cabbageMatchItems (line, items);

            // value(N) viene letto letteralmente, nessuna conversione
            // 1-based/0-based: il campo Default del pannello Choice deve
            // mostrare lo stesso numero scritto nel .csd.
            double value = 0.0;
            cabbageMatchValueNumber (line, value);

            ChoiceParamSlot slot;
            slot.channelName = channelName;

            for (int i = 0; i < juce::jmin (items.size(), maxChoiceOptions); ++i)
                slot.optionLabels.add (items[i]);

            // Cabbage: value(n) della combobox parte da 1 (prima voce = 1);
            // lo slot usa l'indice 0-based. Senza "- 1" il default cadeva
            // sulla voce successiva (e la patch partiva, p.es., con la
            // forma d'onda o il modo sbagliati).
            slot.defaultIndex = juce::jlimit (0, juce::jmax (0, slot.optionLabels.size() - 1), (int) value - 1);
            setChoiceParamSlot (choiceIndex, slot);
            pushDefaultToHost (getChoiceParamID (choiceIndex));
            ++choiceIndex;
        }
        else if (identifier == "listbox")
        {
            // Nessun parametro DAW per questo widget - vedi la tabella nel
            // commento di importCabbageParameters in PluginProcessor.h.
            ++skippedListbox;
        }
    }

    // Un canale, un parametro: in Cabbage lo stesso canale puo' stare su
    // piu' widget (es. un rslider "freq" e un xypad channel("freq","dev")
    // che si rispecchiano). Qui resta il PRIMO widget che l'ha usato; gli
    // altri slot vengono svuotati (stessa regola di "claim" nell'import
    // CsoundQt). Senza, il pannello mostrava il pad E gli slider doppi.
    int skippedDuplicate = 0;
    {
        std::set<juce::String> used;
        for (int i = 0; i < numChannelParams; ++i)
        {
            const auto name = getChannelParamSlot (i).channelName;
            if (name.isNotEmpty() && ! used.insert (name).second) { setChannelParamSlot (i, ChannelParamSlot{}); ++skippedDuplicate; }
        }
        for (int i = 0; i < numBoolParams; ++i)
        {
            const auto name = getBoolParamSlot (i).channelName;
            if (name.isNotEmpty() && ! used.insert (name).second) { setBoolParamSlot (i, BoolParamSlot{}); ++skippedDuplicate; }
        }
        for (int i = 0; i < numChoiceParams; ++i)
        {
            const auto name = getChoiceParamSlot (i).channelName;
            if (name.isNotEmpty() && ! used.insert (name).second) { setChoiceParamSlot (i, ChoiceParamSlot{}); ++skippedDuplicate; }
        }
    }

    juce::String summary;
    summary << "--- Cabbage import: " << channelIndex << " float, " << boolIndex << " bool, "
            << choiceIndex << " choice parameters mapped";

    // Messaggio per tipo (non un conteggio unico "oltre il limite di 16"):
    // il limite per tipo NON e' piu' lo stesso per tutti da quando Float/
    // Int/Bool sono stati estesi a 64/32/32 (Choice resta a 16).
    if (skippedFloat > 0)
        summary << " (" << skippedFloat << " float widget(s) skipped: oltre il limite di " << numChannelParams << ")";
    if (skippedBool > 0)
        summary << " (" << skippedBool << " bool widget(s) skipped: oltre il limite di " << numBoolParams << ")";
    if (skippedChoice > 0)
        summary << " (" << skippedChoice << " choice widget(s) skipped: oltre il limite di " << numChoiceParams << ")";

    if (skippedIndicator > 0)
        summary << " - " << skippedIndicator << " indicator widget(s) skipped to make room (their channel is never read by the code)";
    if (skippedListbox > 0)
        summary << " - " << skippedListbox << " listbox ignorato/i (nessun parametro DAW)";
    if (skippedDuplicate > 0)
        summary << " - " << skippedDuplicate << " widget(s) skipped: channel name already used";

    summary << " ---";
    if (! quietImportMessages) handleMessage (summary);

    return true;
}

void CsoundAudioProcessor::restoreStateFromTree (const juce::ValueTree& state, const juce::String& csdTextToRestore)
{
    setCsdCodeFromFullText (csdTextToRestore);
    applyParamsStructureTree (state);
}

void CsoundAudioProcessor::applyParamsStructureTree (const juce::ValueTree& state)
{
        if (auto apvtsState = state.getChildWithName ("PARAMETERS"); apvtsState.isValid())
            apvts.replaceState (apvtsState);

        {
            const juce::ScopedLock sl (channelParamSlotsLock);

            // Reset preliminare: uno stato salvato con MENO slot assegnati
            // di quelli attualmente in memoria non deve lasciare residui
            // del progetto precedente su uno slot che il nuovo stato non
            // menziona piu'.
            channelParamSlots.fill (ChannelParamSlot{});

            if (auto slotsTree = state.getChildWithName ("CHANNEL_PARAM_SLOTS"); slotsTree.isValid())
            {
                for (auto slotTree : slotsTree)
                {
                    const int index = slotTree.getProperty ("index", -1);

                    if (index >= 0 && index < numChannelParams)
                    {
                        auto& slot = channelParamSlots[(size_t) index];
                        slot.channelName = slotTree.getProperty ("channel", "").toString();
                        slot.minValue    = (float) (double) slotTree.getProperty ("min", 0.0);
                        slot.maxValue    = (float) (double) slotTree.getProperty ("max", 1.0);
                        slot.defaultValue = (float) (double) slotTree.getProperty ("default", 0.0);
                        // default 1.0/0.001 anche per sessioni salvate dalla
                        // vecchia versione a tendina curve (nessuna property
                        // skew/increment presente in quel caso).
                        slot.skew        = (float) (double) slotTree.getProperty ("skew", 1.0);
                        slot.increment   = (float) (double) slotTree.getProperty ("step", 0.001);
                    }
                }
            }
        }

        {
            const juce::ScopedLock sl (intParamSlotsLock);
            intParamSlots.fill (IntParamSlot{});

            if (auto slotsTree = state.getChildWithName ("INT_PARAM_SLOTS"); slotsTree.isValid())
            {
                for (auto slotTree : slotsTree)
                {
                    const int index = slotTree.getProperty ("index", -1);

                    if (index >= 0 && index < numIntParams)
                    {
                        auto& slot = intParamSlots[(size_t) index];
                        slot.channelName = slotTree.getProperty ("channel", "").toString();
                        slot.minValue    = slotTree.getProperty ("min", 0);
                        slot.maxValue    = slotTree.getProperty ("max", 127);
                        slot.defaultValue = slotTree.getProperty ("default", 0);
                    }
                }
            }
        }

        {
            const juce::ScopedLock sl (boolParamSlotsLock);
            boolParamSlots.fill (BoolParamSlot{});

            if (auto slotsTree = state.getChildWithName ("BOOL_PARAM_SLOTS"); slotsTree.isValid())
            {
                for (auto slotTree : slotsTree)
                {
                    const int index = slotTree.getProperty ("index", -1);

                    if (index >= 0 && index < numBoolParams)
                    {
                        auto& slot = boolParamSlots[(size_t) index];
                        slot.channelName  = slotTree.getProperty ("channel", "").toString();
                        slot.defaultValue = (bool) slotTree.getProperty ("default", false);
                        slot.momentary    = (bool) slotTree.getProperty ("momentary", false);
                        slot.eventLine    = slotTree.getProperty ("event", "").toString();
                        slot.eventOffLine = slotTree.getProperty ("eventOff", "").toString();
                    }
                }
            }
        }

        {
            const juce::ScopedLock sl (choiceParamSlotsLock);
            choiceParamSlots.fill (ChoiceParamSlot{});

            if (auto slotsTree = state.getChildWithName ("CHOICE_PARAM_SLOTS"); slotsTree.isValid())
            {
                for (auto slotTree : slotsTree)
                {
                    const int index = slotTree.getProperty ("index", -1);

                    if (index >= 0 && index < numChoiceParams)
                    {
                        auto& slot = choiceParamSlots[(size_t) index];
                        slot.channelName  = slotTree.getProperty ("channel", "").toString();
                        slot.defaultIndex = slotTree.getProperty ("defaultIndex", 0);
                        slot.optionLabels = juce::StringArray::fromLines (slotTree.getProperty ("options", "").toString());
                    }
                }
            }
        }

        {
            const juce::ScopedLock sl (parameterSnapshotsLock);
            auto snaps = state.getChildWithName ("SNAPSHOTS");
            parameterSnapshots = snaps.isValid() ? snaps.createCopy() : juce::ValueTree ("SNAPSHOTS");

        }

        // Nomi, range e testi dei parametri sono cambiati tutti insieme: la DAW
        // va avvisata, come fanno i singoli set*ParamSlot. Mancava: con Load
        // o drag & drop di un .csd la DAW continuava a mostrare i nomi della
        // sessione precedente (funzionava solo all'apertura del plugin,
        // quando l'host legge i parametri dopo setStateInformation).
        // Sul thread dei messaggi: setStateInformation puo' arrivare da un
        // altro thread.
        if (juce::MessageManager::existsAndIsCurrentThread())
        {
            updateHostDisplay (juce::AudioProcessor::ChangeDetails().withParameterInfoChanged (true));
        }
        else
        {
            juce::MessageManager::callAsync ([this, alive = aliveFlag]
            {
                if (alive->load())
                    updateHostDisplay (juce::AudioProcessor::ChangeDetails().withParameterInfoChanged (true));
            });
        }

        // NIENTE ricompilazione qui (a differenza della versione precedente):
        // questa funzione serve sia a setStateInformation (che DEVE
        // ricompilare, vedi scheduleRecompileAfterRestore chiamata li') sia
        // a loadSessionFromText per Load CSD/"Usa versione su disco", dove e'
        // l'editor a chiamare Apply subito dopo - farlo anche qui
        // compilerebbe due volte lo stesso testo.
}

void CsoundAudioProcessor::scheduleRecompileAfterRestore (const juce::String& restoredCsd)
{
    // Segnala che c'e' un ripristino in sospeso: se prepareToPlay non e'
    // ancora stato chiamato sara' lui a compilare questo testo (vedi
    // CsoundAudioProcessor::prepareToPlay).
    pendingStateRestore = true;

    // Ma se il motore e' GIA' in esecuzione, prepareToPlay e' gia'
    // passato - quasi certamente con il .csd di default, perche' questo
    // e' esattamente il caso in cui l'host chiama setStateInformation
    // DOPO prepareToPlay. In quel caso non possiamo aspettare: bisogna
    // ricompilare subito con il testo appena ripristinato, altrimenti
    // il plugin continuerebbe a suonare il .csd sbagliato.
    //
    // compileAndStart richiede di girare sul message thread (vedi il suo
    // jassert) mentre setStateInformation puo' essere chiamata da host
    // diversi su thread diversi: per sicurezza la richiamiamo sempre
    // tramite MessageManager::callAsync, anche quando si e' gia' sul
    // thread dei messaggi (callAsync gestisce correttamente anche quel
    // caso).
    if (isEngineRunning())
    {
        juce::MessageManager::callAsync ([this, restoredCsd, alive = aliveFlag]
        {
            if (! alive->load())
                return;

            pendingStateRestore = false;
            compileAndStart (restoredCsd);
        });
    }
}

//==============================================================================
void CsoundAudioProcessor::messageCallback (CSOUND* cs, int /*attr*/, const char* fmt, va_list args)
{
    if (auto* self = static_cast<CsoundAudioProcessor*> (CsoundAPI::csoundGetHostData (cs)))
    {
        char buffer[2048];
        vsnprintf (buffer, sizeof (buffer), fmt, args);

        // Sezioni di score: contate per riconoscere il giro a vuoto (vedi processBlock)
        if (std::strncmp (buffer, "SECTION ", 8) == 0)
            self->scoreSectionCount.fetch_add (1, std::memory_order_relaxed);

        // Compilazione (message thread, dentro compileAndStart): testo grezzo
        // per l'analisi degli errori con riga - vedi parseCompileErrors.
        if (self->capturingCompileOutput && juce::MessageManager::existsAndIsCurrentThread()
            && self->compileOutput.length() < 200000)
            self->compileOutput << juce::String::fromUTF8 (buffer);

        // Thread audio (print, printk, prints... a ogni nota o k-cycle):
        // niente juce::String, solo una copia in un buffer fisso.
        self->enqueueMessage (buffer);
    }
}

void CsoundAudioProcessor::handleMessage (const juce::String& msg)
{
    enqueueMessage (msg.toRawUTF8());
}

void CsoundAudioProcessor::enqueueMessage (const char* text)
{
    if (text == nullptr)
        return;

    // Spazi/a capo finali tolti (come trimEnd), riga vuota ignorata.
    size_t len = std::strlen (text);
    while (len > 0 && (text[len - 1] == '\n' || text[len - 1] == '\r' || text[len - 1] == ' ' || text[len - 1] == '\t'))
        --len;

    if (len == 0)
        return;

    len = juce::jmin (len, (size_t) kPendingMessageChars - 1);

    const juce::SpinLock::ScopedLockType sl (pendingMessagesLock);
    auto& count = pendingCounts[pendingWriteIndex];

    if (count < kMaxPendingMessages)
    {
        auto& slot = pendingBuffers[pendingWriteIndex][(size_t) count++];
        std::memcpy (slot.text, text, len);
        slot.text[len] = 0;
    }
    else
    {
        ++droppedMessages;
    }
}

void CsoundAudioProcessor::markSlotEventsDirty()
{
    slotEventsDirty = true;
    slotEventsChangedAt = juce::Time::getMillisecondCounter();
}

void CsoundAudioProcessor::refreshSlotEventsInstrument()
{
    auto* cs = activeCsound.load();
    if (cs == nullptr || ! ready.load() || CsoundAPI::csoundCompileOrc == nullptr)
        return;

    std::vector<cabbageImport::EventButton> buttons;
    juce::String signature;
    for (int i = 0; i < numBoolParams; ++i)
    {
        const auto s = getBoolParamSlot (i);
        if (s.channelName.isNotEmpty() && (s.eventLine.trim().isNotEmpty() || s.eventOffLine.trim().isNotEmpty()))
        {
            buttons.push_back ({ s.channelName, s.eventLine.trim(), s.eventOffLine.trim() });
            signature << s.channelName << "\x01" << s.eventLine.trim() << "\x01" << s.eventOffLine.trim() << "\n";
        }
    }

    if (signature == slotEventsSignature)
        return;   // niente di nuovo (es. Apply senza righe EVENT)
    const bool hadEvents = slotEventsSignature.isNotEmpty();
    slotEventsSignature = signature;
    if (buttons.empty() && ! hadEvents)
        return;

    const auto orc = cabbageImport::csoundSlotEventsOrc (buttons, ++slotEventsGeneration);
    if (CsoundAPI::csoundCompileOrc (cs, orc.toRawUTF8(), 1) != 0)
        enqueueMessage ("--- Button EVENT lines: the code could not be compiled (see errors above) ---");
}

void CsoundAudioProcessor::timerCallback()
{
    applyChannelValuesFromCsound();
    flushPendingMessages();

    // Righe EVENT dei Toggle: ricompila poco dopo l'ultima modifica.
    if (slotEventsDirty && juce::Time::getMillisecondCounter() - slotEventsChangedAt > 400)
    {
        slotEventsDirty = false;
        refreshSlotEventsInstrument();
    }

    if (engineFinishedPending.exchange (false))
        listeners.call ([] (Listener& l) { l.csoundEngineStopped(); });
}

void CsoundAudioProcessor::flushPendingMessages()
{
    int readIndex = 0, count = 0, dropped = 0;
    {
        const juce::SpinLock::ScopedLockType sl (pendingMessagesLock);
        readIndex = pendingWriteIndex;
        count = pendingCounts[readIndex];
        pendingWriteIndex = 1 - readIndex;
        pendingCounts[pendingWriteIndex] = 0;
        dropped = droppedMessages;
        droppedMessages = 0;
    }

    juce::StringArray incoming;
    incoming.ensureStorageAllocated (count);

    for (int i = 0; i < count; ++i)
    {
        const auto msg = juce::String::fromUTF8 (pendingBuffers[readIndex][(size_t) i].text);

        // Banner di avvio del motore: versione/precisione/data di build e
        // commit della libreria (vedi getCsoundBuildInfo).
        if (msg.startsWith ("Csound version") || msg.contains ("[commit:"))
        {
            const juce::SpinLock::ScopedLockType sl (pendingMessagesLock);
            if (msg.startsWith ("Csound version")) csoundBannerLine = msg;
            else                                   csoundCommitLine = msg.trim();
        }

        incoming.add (msg);
    }

    if (! incoming.isEmpty())
        scanRuntimeErrors (incoming);

    const auto now = juce::Time::getMillisecondCounter();
    juce::StringArray out;

    auto shortened = [] (const juce::String& m)
    {
        return m.length() > 80 ? m.substring (0, 77) + "..." : m;
    };

    // Finestre scadute: riassunto delle ripetizioni soppresse, poi la
    // finestra si chiude (la prossima occorrenza ne apre una nuova e torna
    // a essere mostrata).
    for (auto it = repeatWindows.begin(); it != repeatWindows.end();)
    {
        if (now - it->second.startMs >= (juce::uint32) kRepeatWindowMs)
        {
            if (it->second.suppressed > 0)
                out.add ("--- previous message repeated " + juce::String (it->second.suppressed)
                         + " more time(s): " + shortened (it->first) + " ---");
            it = repeatWindows.erase (it);
        }
        else
        {
            ++it;
        }
    }

    int floodSuppressed = 0;

    // Errori e avvisi passano SEMPRE, anche durante un flood (es. le 70 righe
    // "defining argument" di una macro espansa 16 volte nascondevano l'INIT
    // ERROR che disattivava lo strumento).
    auto isImportant = [] (const juce::String& m)
    {
        return m.containsIgnoreCase ("error") || m.contains ("deactivated") || m.containsIgnoreCase ("warning")
            || m.contains ("Unable to") || m.contains ("cannot") || m.contains ("not found")
            || m.containsIgnoreCase ("undefined") || m.contains ("used before defined") || m.startsWith ("---");
    };

    for (auto& m : incoming)
    {
        if (isImportant (m))
        {
            out.add (m);
            continue;
        }

        // Flood: oltre il limite di righe per blocco i messaggi si contano
        // soltanto (niente filtro ripetizioni, che costerebbe una ricerca
        // nella mappa per ogni messaggio).
        if (out.size() >= kMaxLinesPerFlush)
        {
            ++floodSuppressed;
            continue;
        }

        // Troppi testi diversi in finestra (es. print/printk con valori che
        // cambiano): niente nuove finestre, la riga passa e basta.
        if (repeatWindows.find (m) == repeatWindows.end() && (int) repeatWindows.size() >= kMaxRepeatWindows)
        {
            out.add (m);
            continue;
        }

        auto& w = repeatWindows[m];

        if (w.shown == 0 && w.suppressed == 0)
            w.startMs = now;

        if (w.shown >= kMaxIdenticalMessagesPerWindow)
        {
            ++w.suppressed;
            continue;
        }

        if (out.size() >= kMaxLinesPerFlush)
        {
            ++floodSuppressed;   // flood di messaggi DIVERSI: non mostrati
            continue;
        }

        ++w.shown;
        out.add (m);
    }

    if (floodSuppressed > 0)
        out.add ("--- " + juce::String (floodSuppressed) + " message(s) not shown (console flood) ---");

    if (dropped > 0)
        out.add ("--- " + juce::String (dropped) + " message(s) lost (output too fast) ---");

    if (out.isEmpty())
        return;

    {
        const juce::ScopedLock sl (messageHistoryLock);
        messageHistory.addArray (out);

        if (messageHistory.size() > messageHistoryCapacity)
            messageHistory.removeRange (0, messageHistory.size() - messageHistoryCapacity);
    }

    listeners.call ([&out] (Listener& l) { l.csoundMessagesReceived (out); });
}

//==============================================================================
// Errori con numero di riga (segni nell'editor) - vedi getCodeDiagnostics().
juce::Array<CsoundAudioProcessor::CodeDiagnostic> CsoundAudioProcessor::parseCompileErrors (const juce::String& csoundOutput)
{
    // Csound stampa gli errori in formati diversi a seconda della versione:
    //   Csound 6:  "error: syntax error, unexpected ')' ... from file x.csd (1), line 232:"
    //   Csound 7:  "syntax error, unexpected ')', expecting ... (token ")"),"
    //              " line 12, columns 16,16"
    //              "from file *string* (1)"
    //   semantica: "error:  Unable to find opcode entry for 'x' ..." ... "Line: 17"
    // Si cerca quindi riga per riga un "line N" / "Line: N" e, nelle righe
    // appena precedenti (o nella stessa), il testo dell'errore.
    juce::Array<CodeDiagnostic> result;

    const auto lines = juce::StringArray::fromLines (csoundOutput);

    static const std::regex lineRe  (R"(\b(?:line\s+|Line:\s*)(\d+))");
    static const std::regex levelRe (R"(from file [^\n]*?\((\d+)\))");

    auto isErrorText = [] (const juce::String& t)
    {
        return t.containsIgnoreCase ("error") || t.contains ("unexpected") || t.contains ("Unable to find")
            || t.contains ("not found") || t.containsIgnoreCase ("undefined") || t.contains ("used before defined");
    };

    auto nestingLevelAbove1 = [] (const juce::String& t)
    {
        const auto str = t.toStdString();

        for (std::sregex_iterator it (str.begin(), str.end(), levelRe), stop; it != stop; ++it)
            if (juce::String ((*it)[1].str()).getIntValue() > 1)
                return true;

        return false;
    };

    for (int i = 0; i < lines.size(); ++i)
    {
        const auto& current = lines[i];

        // INIT/PERF ERROR: gestiti da scanRuntimeErrors.
        if (current.contains (" ERROR in instr ") || current.startsWith ("---"))
            continue;

        const auto str = current.toStdString();
        std::smatch lineMatch;

        if (! std::regex_search (str, lineMatch, lineRe))
            continue;

        const int line = juce::String (lineMatch[1].str()).getIntValue();

        if (line <= 0)
            continue;

        // Testo dell'errore: la stessa riga (parte prima di "line N") se ne
        // contiene uno, altrimenti la riga d'errore piu' vicina sopra (max 4).
        juce::String message;
        int messageIndex = -1;

        const auto before = juce::String (str.substr (0, (size_t) lineMatch.position (0)));

        if (isErrorText (before))
        {
            message = before;
            messageIndex = i;
        }
        else
        {
            for (int k = i - 1; k >= juce::jmax (0, i - 4); --k)
            {
                if (lines[k].contains (" ERROR in instr ") || lines[k].startsWith ("---"))
                    break;

                if (isErrorText (lines[k]))
                {
                    message = lines[k];
                    messageIndex = k;
                    break;
                }
            }
        }

        if (messageIndex < 0)
            continue; // "line N" che non appartiene a un errore

        // Dentro una macro o un #include la riga non e' del file principale:
        // controlla le righe "from file ... (n)" attorno all'errore.
        bool nested = false;

        for (int k = messageIndex; k <= juce::jmin (lines.size() - 1, i + 2); ++k)
            if (nestingLevelAbove1 (lines[k]))
                nested = true;

        if (nested)
            continue;

        message = message.upToFirstOccurrenceOf ("from file", false, false).trim();

        if (message.startsWithIgnoreCase ("error:"))
            message = message.substring (6).trim();

        while (message.endsWithChar (',') || message.endsWithChar (';'))
            message = message.dropLastCharacters (1).trim();

        // "...matching argument types:" -> aggiunge la riga seguente ("Found: outch ak")
        if (message.endsWithChar (':') && messageIndex + 1 < lines.size() && messageIndex + 1 != i)
        {
            const auto next = lines[messageIndex + 1].trim();

            if (next.isNotEmpty() && ! next.startsWith ("from file") && ! next.startsWith (">>>"))
                message << " " << next;
        }

        if (message.isEmpty())
            message = "Csound error";

        bool duplicate = false;

        for (const auto& d : result)
            if (d.line == line)
                duplicate = true;

        if (! duplicate)
            result.add ({ line, message, false });
    }

    return result;
}

void CsoundAudioProcessor::finishCompileDiagnostics()
{
    capturingCompileOutput = false;
    codeDiagnostics = parseCompileErrors (compileOutput);

    // Riscontro in console: quali righe sono state segnate nell'editor, o
    // perche' nessuna (errore senza numero di riga, o dentro una macro).
    if (! codeDiagnostics.isEmpty())
    {
        juce::StringArray lines;

        for (const auto& d : codeDiagnostics)
            lines.add (juce::String (d.line));

        handleMessage ("--- Error marked in the editor at line " + lines.joinIntoString (", ") + " ---");
    }
    else if (compileOutput.containsIgnoreCase ("error"))
    {
        handleMessage ("--- Error without a usable line number (or inside a macro/#include): see the messages above ---");
    }

    compileOutput.clear();

    listeners.call ([] (Listener& l) { l.csoundDiagnosticsChanged(); });
}

void CsoundAudioProcessor::scanRuntimeErrors (const juce::StringArray& messages)
{
    // "INIT ERROR in instr 2 (opcode oscili.kk) line 23: " seguito (spesso
    // in un messaggio a parte) dalla spiegazione; idem "PERF ERROR".
    static const std::regex runtimeRe (R"((INIT|PERF) ERROR in instr [^\n]*?line (\d+))");

    bool changed = false;

    for (int i = 0; i < messages.size(); ++i)
    {
        const auto& m = messages[i];

        if (! m.contains (" ERROR in instr "))
            continue;

        const auto str = m.toStdString();
        std::smatch match;

        if (! std::regex_search (str, match, runtimeRe))
            continue;

        const int line = juce::String (match[2].str()).getIntValue();

        bool known = false;

        for (const auto& d : codeDiagnostics)
            if (d.line == line)
                known = true;

        if (known || line <= 0 || codeDiagnostics.size() >= 64)
            continue;

        auto message = m.trim();

        if (message.endsWithChar (':') && i + 1 < messages.size() && ! messages[i + 1].contains (" ERROR "))
            message << " " << messages[i + 1].trim();

        codeDiagnostics.add ({ line, message.substring (0, 300), true });
        changed = true;
    }

    if (changed)
        listeners.call ([] (Listener& l) { l.csoundDiagnosticsChanged(); });
}

juce::StringArray CsoundAudioProcessor::getMessageHistory() const
{
    const juce::ScopedLock sl (messageHistoryLock);
    return messageHistory;
}

juce::Array<CsoundLiveOpcodeInfo> CsoundAudioProcessor::getOpcodeSignatures() const
{
    juce::Array<CsoundLiveOpcodeInfo> result;

    CSOUND* cs = activeCsound.load();
    if (cs == nullptr)
        return result;

    // csoundNewOpcodeList/opcodeListEntry/csoundDisposeOpcodeList: presenti
    // anche nella vera Csound 7.0.0 (dichiarate in csound_misc.h, non piu'
    // in csound.h, ma stessi campi opname/outypes/intypes - verificato con
    // grep sull'header del framework reale appena copiato) - stessa fonte
    // usata con Csound 6 per coprire TUTTI gli opcode effettivamente
    // disponibili (vedi CsoundOpcodeHelp.h).
    opcodeListEntry* list = nullptr;
    const int count = CsoundAPI::csoundNewOpcodeList (cs, &list);

    if (count > 0 && list != nullptr)
    {
        result.ensureStorageAllocated (count);

        for (int i = 0; i < count; ++i)
        {
            CsoundLiveOpcodeInfo info;
            info.name     = list[i].opname  != nullptr ? juce::String (list[i].opname)  : juce::String();
            info.outTypes = list[i].outypes != nullptr ? juce::String (list[i].outypes) : juce::String();
            info.inTypes  = list[i].intypes != nullptr ? juce::String (list[i].intypes) : juce::String();

            if (info.name.isNotEmpty())
                result.add (info);
        }
    }

    if (list != nullptr)
        CsoundAPI::csoundDisposeOpcodeList (cs, list);

    return result;
}

//==============================================================================
// Bridge MIDI: i 6 callback sotto sono registrati in compileAndStart() dopo
// CsoundAPI::csoundSetHostMIDIIO(cs). Girano tutti sul thread audio,
// dentro la chiamata a CsoundAPI::csoundPerformKsmps() in processBlock().
int CsoundAudioProcessor::midiInOpenCallback (CSOUND* cs, void** userData, const char* /*devName*/)
{
    *userData = CsoundAPI::csoundGetHostData (cs);
    return 0;
}

int CsoundAudioProcessor::midiInReadCallback (CSOUND* /*cs*/, void* userData, unsigned char* buffer, int nBytes)
{
    auto* self = static_cast<CsoundAudioProcessor*> (userData);

    if (self == nullptr)
        return 0;

    int written = 0;

    while (self->incomingMidiQueue.size() > 0)
    {
        const auto& msg = self->incomingMidiQueue.getReference (0);
        const int size = msg.getRawDataSize();

        if (written + size > nBytes)
            break;

        std::memcpy (buffer + written, msg.getRawData(), (size_t) size);
        written += size;

        self->incomingMidiQueue.remove (0);
    }

    return written;
}

int CsoundAudioProcessor::midiInCloseCallback (CSOUND* /*cs*/, void* /*userData*/)
{
    return 0;
}

int CsoundAudioProcessor::midiOutOpenCallback (CSOUND* cs, void** userData, const char* /*devName*/)
{
    *userData = CsoundAPI::csoundGetHostData (cs);
    return 0;
}

int CsoundAudioProcessor::midiOutWriteCallback (CSOUND* /*cs*/, void* userData, const unsigned char* buffer, int nBytes)
{
    auto* self = static_cast<CsoundAudioProcessor*> (userData);

    if (self == nullptr || self->outgoingMidiBuffer == nullptr || nBytes <= 0)
        return 0;

    // Posizione nel blocco: dove comincia l'uscita del ciclo k in corso
    // (midiOutSampleOffset, impostato in processBlock prima di
    // csoundPerformKsmps) - precisione di un ksmps invece che di un blocco.
    // Overload con i byte grezzi: niente juce::MidiMessage temporaneo (per i
    // sysex allocherebbe) - il buffer e' preallocato (vedi outgoingMidi).
    self->outgoingMidiBuffer->addEvent (buffer, nBytes, self->midiOutSampleOffset);

    return nBytes;
}

int CsoundAudioProcessor::midiOutCloseCallback (CSOUND* /*cs*/, void* /*userData*/)
{
    return 0;
}

juce::String CsoundAudioProcessor::getCsoundVersionString()
{
    // csoundGetVersion(): intero "major*1000 + minor*10 + patch" (es. 7000
    // = 7.0.0, 6180 = 6.18.0), letto dalla libreria statica linkata, non
    // da una costante nostra. (Csound 7 non espone piu' csoundGetAPIVersion.)
    const int version = ::csoundGetVersion();

    juce::String s;
    s << (version / 1000) << "." << ((version / 10) % 100) << "." << (version % 10)
      << (::csoundGetSizeOfMYFLT() == 8 ? " (double samples)" : " (float samples)");
    return s;
}

juce::String CsoundAudioProcessor::getCsoundBuildInfo() const
{
    juce::String banner, commit;
    {
        const juce::SpinLock::ScopedLockType sl (pendingMessagesLock);
        banner = csoundBannerLine;
        commit = csoundCommitLine;
    }

    // "Csound version 7.0.0 (double samples) Oct  9 2026" -> solo la data
    // di build (versione e precisione sono gia' in getCsoundVersionString).
    juce::String info;
    const auto closeParen = banner.lastIndexOfChar (')');

    if (closeParen >= 0)
    {
        const auto date = banner.substring (closeParen + 1).trim();
        if (date.isNotEmpty())
            info << "built " << date;
    }

    if (commit.isNotEmpty())
    {
        const auto hash = commit.fromFirstOccurrenceOf ("[commit:", false, false).upToFirstOccurrenceOf ("]", false, false).trim();
        if (hash.isNotEmpty())
            info << (info.isEmpty() ? "" : " - ") << "commit " << hash.substring (0, 12);
    }

    return info;
}

juce::String CsoundAudioProcessor::emptyCsdText()
{
    return R"CSD(<CsoundSynthesizer>
<CsOptions>
-m0 -Ma
;
; Audio files (diskin2, soundin, GEN01...): just write the file name,
; e.g. diskin2 "loop.wav". Csound looks for it in the folder of the
; linked .csd, then in the apeCsound SSDIR folder
; (macOS: ~/Documents/apeCsound/SSDIR). To copy files there use
; "Import Files..." in the file name menu (iOS: also "Manage Files...").
; Files written by Csound (fout, -o file) without a path go to the
; apeCsound SFDIR folder (macOS: ~/Documents/apeCsound/SFDIR); analysis
; files are searched in apeCsound/SADIR, #include files in apeCsound/INCDIR.
; Menu > Config > Extra Folders adds more folders or changes
; where files are written.
</CsOptions>
<CsInstruments>

sr       = 44100
ksmps    = 32
nchnls   = 2
nchnls_i = 2
0dbfs    = 1

</CsInstruments>
<CsScore>
e
</CsScore>
</CsoundSynthesizer>
)CSD";
}

juce::String CsoundAudioProcessor::defaultCsdText()
{
    // nchnls_i dichiara i canali di INGRESSO (bus Input del plugin, es.
    // microfono con la Standalone, o sidechain in una DAW): letti nel
    // .csd con l'opcode "inch". nchnls resta per i canali di USCITA.
    return R"CSD(<CsoundSynthesizer>
<CsOptions>
-m0 -Ma
;
; Audio files (diskin2, soundin, GEN01...): just write the file name,
; e.g. diskin2 "loop.wav". Csound looks for it in the folder of the
; linked .csd, then in the apeCsound SSDIR folder
; (macOS: ~/Documents/apeCsound/SSDIR). To copy files there use
; "Import Files..." in the file name menu (iOS: also "Manage Files...").
; Files written by Csound (fout, -o file) without a path go to the
; apeCsound SFDIR folder (macOS: ~/Documents/apeCsound/SFDIR); analysis
; files are searched in apeCsound/SADIR, #include files in apeCsound/INCDIR.
; Menu > Config > Extra Folders adds more folders or changes
; where files are written.
</CsOptions>
<CsInstruments>

; =========================================================
; HEADER - how apeCsound treats these values
; =========================================================
; sr      : overridden by the DAW sample rate (whatever is written here).
; ksmps   : respected as declared. It is also the plugin latency
;           (reported to the DAW, which compensates it): keep it small
;           (16-64) when processing live input.
; nchnls  : the value declared HERE is what Csound runs with (default,
;           Config > "Follow CSD nchnls" enabled): the code behaves the
;           same on any track. "outch n" goes to channel n of the track;
;           if the CSD has more channels than the track the extra ones are
;           silent, if the track has more they stay silent. Set the track
;           channel count in the DAW to hear them all (REAPER: track
;           routing > channels). A mismatch is reported in the console.
;           If nchnls is NOT declared, the track channel count is used
;           (minimum 2, because "outs" needs two).
;           Disabling "Follow CSD nchnls" makes Csound always follow the
;           track instead, whatever is written here.
; nchnls_i: same rule for the inputs read with "inch 1", "inch 2", ...
;           A channel beyond the track inputs reads silence.
; outs/outch/out: write to the plugin outputs 1, 2, ... up to nchnls.

sr       = 44100
ksmps    = 10
nchnls   = 2
nchnls_i = 2
0dbfs    = 1

; Assign MIDI all channels to the synth instrument
massign 0, 1

; =========================================================
; INSTRUMENT 1: MIDI SYNTH
; Generates a band limited oscillator, controlled by MIDI notes
; =========================================================

instr 1

    ; Get the MIDI note number
    inote notnum

    ; Convert MIDI note number to frequency in Hz
    icps = cpsmidinn(inote)

    ; Convert MIDI velocity to amplitude
    iamp = ampmidi(0.5)
    
    ; "@group Name" puts the parameters read below it under one label in
    ; the Parameters panel (until the next @group or the end of the instr).
    ; @group Synth
    ;MENU: Options=Sawtooth,Square/PWM,Pulse; Default=Sawtooth
    iWave chnget "Wave"
    
    ; Attack time.
    iattack = 0.05
    ; Decay time.
    idecay = 0
    ; Sustain level.
    isustain = 1
    ; Release time.
    irelease = 0.5
    aenv madsr iattack, idecay, isustain, irelease
    asig vco aenv*iamp, icps, iWave, 0.5
    
    ; Send the synth audio to the plugin outputs 1 and 2
    ; (outch n works up to nchnls: on a 4-channel track you can also
    ; write outch 3, aSig / outch 4, aSig)
    outch 1, asig
    outch 2, asig

endin


; =========================================================
; INSTRUMENT 2: AUDIO INPUT EFFECT
; Reads stereo audio from the DAW track input (inch 1 / inch 2)
; and applies a feedback delay
; =========================================================

instr 2

    ; Read audio from the plugin inputs (nchnls_i channels available)
    aInL inch 1
    aInR inch 2

    ; Delay parameters
    idelay = 1

    ; @group Delay
    ;SLIDER FLOAT: Min=0; Max=1; Skew=1; Step=0.001
    kdelay chnget "Delay"

    ;SLIDER FLOAT: Min=0; Max=0.98; Skew=1; Step=0.001
    kfb chnget "Feedback"

    ; Smoothing: niente salti quando muovi gli slider.
    ; Tempo minimo 1 ms (deltap3 ha bisogno di un minimo di campioni),
    ; partenza dal valore attuale per evitare la "rampa" iniziale da 0.
    kdelay   limit   kdelay, 0.001, idelay - 0.01
    kTime    portk   kdelay, 0.15, i(kdelay)
    aTime    interp  kTime                   ; tempo a-rate: lettura continua
    kfbS     portk   kfb, 0.05, i(kfb)

    ; Left channel delay line
    aDL delayr idelay
    aL  deltap3 aTime
    delayw aInL + (aL * kfbS)

    ; Right channel delay line
    aDR delayr idelay
    aR  deltap3 aTime
    delayw aInR + (aR * kfbS)

    ; Mix dry input with the delayed signal
    aOutL = aInL + (aL * 0.5)
    aOutR = aInR + (aR * 0.5)

    ; Send the processed audio to the plugin outputs 1 and 2
    ; (outch n works up to nchnls: on a 4-channel track you can also
    ; write outch 3, aSig / outch 4, aSig)
    outch 1, aOutL
    outch 2, aOutR

endin

</CsInstruments>
<CsScore>
f 1 0 65536 10 1    ; a sine wave.

; Keep the audio effect running continuously
i 2 0 z
e
</CsScore>
</CsoundSynthesizer>

<apeCsoundParams>
<?xml version="1.0" encoding="UTF-8"?>

<APE_CSOUND_STATE>
  <CHANNEL_PARAM_SLOTS>
    <SLOT index="0" channel="Delay" min="0.0" max="1.0" default="0.300000011920929"
          skew="1.0" step="0.001000000047497451"/>
    <SLOT index="1" channel="Feedback" min="0.0" max="0.9800000190734863"
          default="0.4000000059604645" skew="1.0" step="0.001000000047497451"/>
  </CHANNEL_PARAM_SLOTS>
  <INT_PARAM_SLOTS/>
  <BOOL_PARAM_SLOTS/>
  <CHOICE_PARAM_SLOTS>
    <SLOT index="0" channel="Wave" defaultIndex="0" options="Sawtooth&#10;Square/PWM&#10;Pulse"/>
  </CHOICE_PARAM_SLOTS>
</APE_CSOUND_STATE>

</apeCsoundParams>

)CSD";
}

//==============================================================================
// Punto d'ingresso richiesto dal plugin client di JUCE (Standalone/VST3/AU
// chiamano tutti questa funzione per ottenere l'istanza del processor).
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new CsoundAudioProcessor();
}

//==============================================================================
// Watch / Listen (vista Algorithm). In fondo al file perche' servono le
// strutture INSDS / INSTRTXT (csoundCore.h, attraverso csdl.h come per i
// plugin di Csound) e csdebug.h, che definiscono macro che il resto del file
// non deve vedere.
#include "csdl.h"
#include "csdebug.h"

void CsoundAudioProcessor::setLiveVariables (const juce::String& instrName, const juce::StringArray& variables)
{
    jassert (juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* cs = activeCsound.load();
    if (cs == nullptr || variables.isEmpty())
    {
        clearLiveVariables();
        return;
    }

    LiveRequest r;
    const auto name = instrName.trim().unquoted();
    r.insno = name.containsOnly ("0123456789") ? name.getIntValue() : (int) ::csoundGetInstrNumber (cs, name.toRawUTF8());
    if (r.insno <= 0)
    {
        clearLiveVariables();
        return;
    }
    r.count = juce::jmin (kMaxLiveVars, variables.size());
    for (int i = 0; i < r.count; ++i)
        variables[i].copyToUTF8 (r.vars[i], sizeof (r.vars[i]));
    {
        const juce::SpinLock::ScopedLockType sl (liveLock);
        livePending = r;
    }
    for (auto& v : liveValues) v.store (0.0f);
    for (auto& t : liveRates)  t.store (0);
    liveListenIndex.store (-1);
    liveScopeIndex.store (-1);
    liveFound.store (false);
    liveGeneration.fetch_add (1);
    liveActive.store (true);
}

void CsoundAudioProcessor::clearLiveVariables()
{
    liveActive.store (false);
    liveFound.store (false);
    liveListenIndex.store (-1);
    liveScopeIndex.store (-1);
}

float CsoundAudioProcessor::getLiveValue (int index) const noexcept
{
    return index >= 0 && index < kMaxLiveVars ? liveValues[(size_t) index].load (std::memory_order_relaxed) : 0.0f;
}

char CsoundAudioProcessor::getLiveRate (int index) const noexcept
{
    return index >= 0 && index < kMaxLiveVars ? liveRates[(size_t) index].load (std::memory_order_relaxed) : (char) 0;
}

void CsoundAudioProcessor::copyLiveScope (float* dest, int numSamples) const noexcept
{
    // gli ultimi numSamples campioni, dal piu' vecchio (lettura senza lock:
    // al peggio un pezzo appena sovrascritto, per un disegno non conta)
    const int w = liveScopeWrite.load (std::memory_order_relaxed);
    numSamples = juce::jmin (numSamples, kLiveScopeSize);
    for (int i = 0; i < numSamples; ++i)
        dest[i] = liveScope[(size_t) ((w - numSamples + i + kLiveScopeSize * 2) % kLiveScopeSize)];
}

void CsoundAudioProcessor::resetLiveCache() noexcept
{
    // motore distrutto o sostituito (processing sospeso): niente puntatori vecchi
    liveAnchor = nullptr;
    liveInstr = nullptr;
    liveVarPtrs.fill (nullptr);
    liveListenValid = false;
    liveSeenGeneration = -1;
}

void CsoundAudioProcessor::liveAfterKsmps (CSOUND* cs) noexcept
{
    liveListenValid = false;

    // nuova richiesta dal message thread (se il lock e' occupato, al prossimo ksmps)
    const int gen = liveGeneration.load();
    if (gen != liveSeenGeneration)
    {
        const juce::SpinLock::ScopedTryLockType sl (liveLock);
        if (! sl.isLocked())
            return;
        liveCurrent = livePending;
        liveSeenGeneration = gen;
        liveInstr = nullptr;
    }

    // la catena delle istanze attive: la sua "ancora" si ricava una volta per
    // motore dalla prima istanza attiva (il suo prvact); l'API del debugger
    // alloca, quindi solo finche' non la si e' trovata, ogni 16 ksmps.
    if (! findLiveAnchor (cs))
    {
        liveFound.store (false, std::memory_order_relaxed);
        return;
    }

    // l'istanza attiva piu' recente dello strumento
    INSDS* found = nullptr;
    for (auto* ip = static_cast<INSDS*> (liveAnchor)->nxtact; ip != nullptr; ip = ip->nxtact)
        if (ip->insno == liveCurrent.insno && ip->actflg)
            found = ip;
    if (found == nullptr || found->lclbas == nullptr || found->instr == nullptr)
    {
        liveFound.store (false, std::memory_order_relaxed);
        return;
    }

    if (found->instr != liveInstr)
    {
        liveInstr = found->instr;
        for (int i = 0; i < liveCurrent.count; ++i)
        {
            const auto* v = found->instr->varPool != nullptr ? csoundFindVariableWithName (cs, found->instr->varPool, liveCurrent.vars[i]) : nullptr;
            char rate = 0;
            if (v != nullptr && v->varType != nullptr && v->varType->varTypeName != nullptr && v->dimensions == 0)
            {
                const char t = v->varType->varTypeName[0];
                if (t == 'a' || t == 'k' || t == 'i') rate = t;
            }
            liveVarPtrs[(size_t) i] = rate != 0 ? v : nullptr;
            liveRates[(size_t) i].store (rate, std::memory_order_relaxed);
        }
    }

    const int n = juce::jmin (csKsmps, (int) found->ksmps, (int) liveListenBuffer.size());
    const int listen = liveListenIndex.load (std::memory_order_relaxed);
    const int scope  = liveScopeIndex.load (std::memory_order_relaxed);
    for (int i = 0; i < liveCurrent.count; ++i)
    {
        const auto* var = static_cast<const CS_VARIABLE*> (liveVarPtrs[(size_t) i]);
        if (var == nullptr) continue;
        const cs_float* p = found->lclbas + var->memBlockIndex;
        if (liveRates[(size_t) i].load (std::memory_order_relaxed) == 'a')
        {
            double sum = 0.0;
            for (int s = 0; s < n; ++s) sum += (double) p[s] * (double) p[s];
            liveValues[(size_t) i].store ((float) (n > 0 ? std::sqrt (sum / n) * (double) csOutScale : 0.0), std::memory_order_relaxed);
            if (i == listen && n == csKsmps)
            {
                for (int s = 0; s < n; ++s) liveListenBuffer[(size_t) s] = p[s];
                liveListenValid = true;
            }
            if (i == scope)
            {
                int w = liveScopeWrite.load (std::memory_order_relaxed);
                for (int s = 0; s < n; ++s) { liveScope[(size_t) w] = (float) p[s] * csOutScale; w = (w + 1) % kLiveScopeSize; }
                liveScopeWrite.store (w, std::memory_order_relaxed);
            }
        }
        else
            liveValues[(size_t) i].store ((float) p[0], std::memory_order_relaxed);
    }
    liveFound.store (true, std::memory_order_relaxed);
}

bool CsoundAudioProcessor::findLiveAnchor (CSOUND* cs) noexcept
{
    if (liveAnchor != nullptr)
        return true;
    if ((++liveRetry & 15) != 0)
        return false;
    if (auto* list = csoundDebugGetInstrInstances (cs))
    {
        if (auto* first = static_cast<INSDS*> (list->instrptr))
            liveAnchor = first->prvact;
        csoundDebugFreeInstrInstances (cs, list);
    }
    return liveAnchor != nullptr;
}

void CsoundAudioProcessor::countActiveNotes (CSOUND* cs) noexcept
{
    std::array<int, kMaxCountedInstr> counts {};
    if (findLiveAnchor (cs))
        for (auto* ip = static_cast<INSDS*> (liveAnchor)->nxtact; ip != nullptr; ip = ip->nxtact)
            if (ip->actflg && ip->insno > 0 && ip->insno < kMaxCountedInstr)
                ++counts[(size_t) ip->insno];
    for (int i = 0; i < kMaxCountedInstr; ++i)
        activeNotes[(size_t) i].store (counts[(size_t) i], std::memory_order_relaxed);
}

int CsoundAudioProcessor::getActiveNotes (const juce::String& instrName) const
{
    auto* cs = activeCsound.load();
    const auto name = instrName.trim().unquoted();
    if (cs == nullptr || name.isEmpty())
        return 0;
    const int insno = name.containsOnly ("0123456789") ? name.getIntValue() : (int) ::csoundGetInstrNumber (cs, name.toRawUTF8());
    return insno > 0 && insno < kMaxCountedInstr ? activeNotes[(size_t) insno].load (std::memory_order_relaxed) : 0;
}
