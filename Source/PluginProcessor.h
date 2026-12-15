#pragma once

#include <JuceHeader.h>
#include <map>
#include <atomic>
#include <array>
#include <cstdarg>

// Csound 7 e' linkata STATICAMENTE (build/csound-install/universal/lib,
// vedi scripts/build_csound_static_macos.sh e CsoundDynamicLib.h). Qui servono
// "csound.h"/"csound_misc.h" per i TIPI (CSOUND, MYFLT/cs_float,
// opcodeListEntry...); tutte le chiamate nel .cpp passano da
// CsoundAPI::csoundXxx (puntatori agganciati da CsoundAPI::load() ai
// simboli statici), cosi' il codice e' rimasto identico a quando la
// libreria veniva caricata a runtime.
//
// API usata (Csound 7, NON compatibile con la sintassi Csound 6 - vedi
// anche i commenti in PluginProcessor.cpp): csoundCreate(hostData,
// opcodedir) a 2 argomenti; niente csoundStop/csoundCleanup (solo
// csoundReset + csoundDestroy); niente csoundCompileCsdText
// (csoundCompileCSD(cs, csd, mode, async) con mode=1 per codice testuale);
// csoundSetHostAudioIO(cs)/csoundSetHostMIDIIO(cs) senza argomenti extra;
// csoundGetChannels(cs, isInput) al posto di csoundGetNchnls/
// csoundGetNchnlsInput; csoundNewOpcodeList/opcodeListEntry/
// csoundDisposeOpcodeList dichiarate in csound_misc.h, non in csound.h.
#include "csound.h"
#include "csound_misc.h"
#include "CsoundDynamicLib.h"
#include "CsoundOpcodeHelp.h"
#include "CsoundGraphs.h"
#include "CsoundChannelDiagnostics.h"
#include "SecurityScopedFile.h"

class CsoundAudioProcessor; // vedi ChannelHostParameter sotto

/**
    Parametro apvts di uno dei 16 slot "macro" (vedi CsoundAudioProcessor::
    ChannelParamSlot): resta un juce::AudioParameterFloat normale (stesso
    range 0..1 fisso, stesso ID fisso - l'host continua a vederlo cosi' per
    l'automazione) ma legge SEMPRE lo slot corrente (owner.getChannelParamSlot)
    per decidere cosa MOSTRARE all'host:
      - getName(): il nome del canale Csound assegnato ("rename"), se non
        vuoto, altrimenti il nome di default "Param N";
      - getText()/getValueForText(): il valore denormalizzato (vero min/max/
        skew/increment), non il numero 0..1 grezzo, cosi' l'host (automazione,
        tooltip) mostra qualcosa di leggibile invece di "0.42";
      - getDefaultValue(): il defaultValue dello slot (denormalizzato come
        sopra), cosi' il "reset to default" dell'host usa il valore scelto
        dall'utente nell'editor dei parametri invece di un fisso 0..1.
    Nessuno stato duplicato: niente da tenere sincronizzato, lo slot in
    CsoundAudioProcessor resta l'unica fonte di verita'. CsoundAudioProcessor::
    setChannelParamSlot chiama updateHostDisplay() dopo ogni modifica, cosi'
    l'host rilegge subito il nome aggiornato (il supporto a parameterInfo
    Changed varia da host a host, ma e' il meccanismo standard JUCE per
    questo).
*/
class ChannelHostParameter final : public juce::AudioParameterFloat
{
public:
    ChannelHostParameter (CsoundAudioProcessor& ownerProcessor, int slotIndex,
                           const juce::ParameterID& paramID, juce::String defaultName);

    juce::String getName (int maximumStringLength) const override;
    juce::String getText (float normalisedValue, int maximumStringLength) const override;
    float getValueForText (const juce::String& text) const override;
    float getDefaultValue() const override;

private:
    CsoundAudioProcessor& owner;
    const int index;
    const juce::String fallbackName;
};

/**
    Stesso disegno di ChannelHostParameter ma per i 16 "macro" parametri
    INTERI (vedi CsoundAudioProcessor::IntParamSlot): un juce::
    AudioParameterInt con range NATIVO fisso 0..intHostRangeMax (mai
    cambiato - e' quello che l'host automatizza/salva), che pero' legge
    sempre lo slot corrente per nome, min/max/default REALI (interi,
    qualsiasi range l'utente scelga nell'editor) e il testo mostrato.
    A differenza di ChannelHostParameter (float, range nativo gia' 0..1)
    qui il range nativo e' 0..intHostRangeMax: denormalizeIntParam/
    normalizeIntParam fanno da ponte tra normalizzato 0..1 (il "linguaggio"
    comune di tutti i RangedAudioParameter - getText/getValueForText/
    getDefaultValue ricevono/restituiscono SEMPRE 0..1, mai il valore
    nativo intero) e il valore intero reale dello slot.
*/
class IntHostParameter final : public juce::AudioParameterInt
{
public:
    IntHostParameter (CsoundAudioProcessor& ownerProcessor, int slotIndex,
                       const juce::ParameterID& paramID, juce::String defaultName);

    juce::String getName (int maximumStringLength) const override;
    juce::String getText (float normalisedValue, int maximumStringLength) const override;
    float getValueForText (const juce::String& text) const override;
    float getDefaultValue() const override;

private:
    CsoundAudioProcessor& owner;
    const int index;
    const juce::String fallbackName;
};

/**
    Stesso disegno di ChannelHostParameter ma per i 16 "macro" parametri
    booleani (vedi CsoundAudioProcessor::BoolParamSlot): un juce::
    AudioParameterBool stabile per l'host (ID/range mai cambiati), che pero'
    legge sempre lo slot corrente per nome visualizzato e default value.
*/
class BoolHostParameter final : public juce::AudioParameterBool
{
public:
    BoolHostParameter (CsoundAudioProcessor& ownerProcessor, int slotIndex,
                        const juce::ParameterID& paramID, juce::String defaultName);

    juce::String getName (int maximumStringLength) const override;
    float getDefaultValue() const override;

private:
    CsoundAudioProcessor& owner;
    const int index;
    const juce::String fallbackName;
};

/**
    Stesso disegno di ChannelHostParameter ma per i 16 "macro" parametri a
    scelta multipla (vedi CsoundAudioProcessor::ChoiceParamSlot): un juce::
    AudioParameterChoice con un numero FISSO di opzioni (CsoundAudioProcessor::
    maxChoiceOptions - stabile per l'host, come numChannelParams/numBoolParams),
    costruito con etichette segnaposto ("1".."N") mai mostrate davvero:
    getName()/getText() leggono sempre lo slot corrente per il nome del
    parametro e le etichette VERE delle opzioni (con fallback "Option N" per
    quelle non rinominate - vedi CsoundAudioProcessor::getChoiceOptionLabel).
*/
class ChoiceHostParameter final : public juce::AudioParameterChoice
{
public:
    ChoiceHostParameter (CsoundAudioProcessor& ownerProcessor, int slotIndex,
                          const juce::ParameterID& paramID, juce::String defaultName,
                          const juce::StringArray& placeholderChoices, int defaultChoiceIndex);

    juce::String getName (int maximumStringLength) const override;
    juce::String getText (float normalisedValue, int maximumStringLength) const override;
    float getDefaultValue() const override;

private:
    CsoundAudioProcessor& owner;
    const int index;
    const juce::String fallbackName;
};

/**
    CsoundAudioProcessor e' il juce::AudioProcessor del plugin: stesso
    identico codice serve sia per l'app Standalone sia per un eventuale
    export VST3/AU in futuro (oggi il progetto ha solo "buildStandalone"
    abilitato in Projucer, ma l'architettura e' gia' pronta per aggiungere
    gli altri formati senza toccare questa classe).

    Csound non apre un proprio device audio (niente -odac): genera i
    campioni internamente (spout) e li copiamo nel buffer che l'host (o il
    wrapper Standalone di JUCE) passa a processBlock(), gestendo la
    differenza tra ksmps (block size interno di Csound) e la dimensione del
    buffer host, che quasi mai coincidono.

    Compilazione/avvio (compileAndStart) va sempre chiamata dal thread dei
    messaggi (es. click sul pulsante Run), mai dal thread audio. Lo scambio
    del puntatore CSOUND* e' protetto con suspendProcessing() + uno
    std::atomic, che per un progetto "serio" andra' sostituito con una coda
    lock-free se si vogliono garanzie real-time piu' rigorose (vedi nota in
    compileAndStart()).
*/
class CsoundAudioProcessor final : public juce::AudioProcessor,
                                   private juce::Timer
{
public:
    struct Listener
    {
        virtual ~Listener() = default;

        // Chiamati sempre sul message thread di JUCE (mai dal thread audio).
        virtual void csoundMessageReceived (const juce::String& message) {}

        // Gli stessi messaggi, consegnati a BLOCCHI (uno ogni ~50 ms, gia'
        // filtrati - vedi flushPendingMessages). Chi deve aggiornare una UI
        // dovrebbe sovrascrivere questa: un aggiornamento per blocco invece
        // che per messaggio. Il default inoltra a csoundMessageReceived.
        virtual void csoundMessagesReceived (const juce::StringArray& messages)
        {
            for (auto& m : messages)
                csoundMessageReceived (m);
        }
        virtual void csoundEngineStarted() {}
        virtual void csoundEngineStopped() {}

        // Chiamato (sul message thread, in modo asincrono) dopo che
        // setStateInformation ha ripristinato una sessione: l'editor, se
        // aperto, deve rileggere codice/mappatura dal processor e mostrare
        // l'eventuale avviso "file non trovato" (vedi isLinkedFileMissing()).
        // Nessun dialogo modale puo' partire da setStateInformation: l'host
        // puo' chiamarla senza UI, durante un bounce offline, o all'apertura
        // di un progetto con molti plugin - per questo e' un avviso in
        // editor, non una finestra.
        virtual void sessionStateRestored() {}

        // Chiamato (sul message thread) da un'azione di undo/redo della
        // cronologia di sessione (vedi getSessionUndoManager): le azioni
        // vivono nel PROCESSOR e sopravvivono alla chiusura dell'editor,
        // quindi non possono riferirsi a componenti UI - notificano qui, e
        // pannello/editor (se aperti) si aggiornano. structureReplaced = true
        // per una sostituzione di sessione intera (Load/Initialize/Relocate):
        // il pannello scarta anche una riga "in sospeso".
        virtual void sessionEditedByUndoRedo (bool /*structureReplaced*/) {}

        // Chiamato (sul message thread) quando l'elenco degli errori con
        // numero di riga cambia - vedi getCodeDiagnostics().
        virtual void csoundDiagnosticsChanged() {}
    };

    // Errore di Csound riferito a una riga del .csd compilato (1-based,
    // contata dall'inizio del testo passato a compileAndStart). runtime =
    // INIT/PERF ERROR arrivato mentre il motore gira, false = compilazione.
    struct CodeDiagnostic
    {
        int line = 0;
        juce::String message;
        bool runtime = false;
    };

    // --- 16 "macro" parametri host (VST3/AU/Standalone) mappabili a canali
    //     Csound (chnget) -------------------------------------------------
    //
    // VST3/AU (e la maggior parte degli host) si aspettano un numero di
    // parametri FISSO, deciso una volta per tutte alla costruzione del
    // processor: non si possono far apparire/scomparire parametri a runtime
    // in modo affidabile. Per questo, come fa Cabbage, pre-allochiamo un
    // pool fisso (numChannelParams) di parametri REALI (automatizzabili,
    // con recall automatico via APVTS) invece di crearne uno per canale.
    //
    // Ogni parametro apvts resta SEMPRE un float normalizzato 0..1, MAI
    // modificato dopo la costruzione (nome, range incluso): e' quello che
    // l'host vede, automatizza e salva, quindi deve restare stabile. Nome
    // "vero" (es. "freq"), range reale (es. 20-2000), skew e increment che
    // l'utente definisce nel futuro editor dei parametri vivono SOLO qui,
    // in ChannelParamSlot: sono usati per denormalizzare
    // il valore 0..1 dell'host nel valore reale da scrivere nel canale
    // Csound (vedi denormalizeChannelParam) e per etichettare la UI
    // nostra (slider nell'editor dei parametri, popup cliccando
    // sull'opcode nel codice) - MAI per rinominare o cambiare range al
    // parametro apvts stesso, che da' problemi su molti host se fatto a
    // runtime.
    static constexpr int numChannelParams = 64;

    // skew: stesso significato di juce::Slider::setSkewFactor (la stessa
    // convenzione usata da Cabbage per il campo skew di range(), verificata
    // contro il comportamento reale di Cabbage) - reshape del normalizzato
    // x (0..1) PRIMA di interpolare linearmente tra min e max, con
    // x' = pow(x, 1/skew). skew=1 e' lineare; skew<1 da' piu' risoluzione
    // vicino a MIN (la parte bassa del range occupa piu' corsa dello
    // slider); skew>1 da' piu' risoluzione vicino a MAX. Funziona con
    // QUALSIASI min/max (anche negativi), a differenza di un esponenziale
    // classico.
    // increment: passo di quantizzazione in unita' REALI (come minValue/
    // maxValue) - il valore denormalizzato viene arrotondato al multiplo
    // di increment piu' vicino a partire da minValue. <= 0 disabilita lo
    // snap (valore continuo).
    struct ChannelParamSlot
    {
        // Vuoto = slot non assegnato a nessun canale Csound (non viene
        // scritto nulla in prepareToPlay/processBlock).
        juce::String channelName;
        float minValue = 0.0f;
        float maxValue = 1.0f;
        float defaultValue = 0.0f; // in unita' REALI (come minValue/maxValue, non normalizzato 0..1)
        float skew = 1.0f;
        float increment = 0.001f;
    };

    /** ID stabile (mai da cambiare, anche in futuro: e' quello con cui host
        e progetti salvati identificano il parametro) del parametro apvts
        per lo slot "index" (0-based, 0..numChannelParams-1). */
    static juce::String getChannelParamID (int index);

    ChannelParamSlot getChannelParamSlot (int index) const;
    void setChannelParamSlot (int index, const ChannelParamSlot& slot);

    /** Converte il valore normalizzato 0..1 del parametro apvts nel valore
        reale (secondo min/max/skew/increment di quello slot) da scrivere
        nel canale Csound. Funzione pura, nessun lock. */
    static double denormalizeChannelParam (const ChannelParamSlot& slot, float normalized);

    /** Inversa di denormalizeChannelParam: dal valore reale al normalizzato
        0..1 - usata da ChannelHostParameter::getValueForText, per quando
        l'utente digita un valore nella casella di automazione dell'host.
        Funzione pura, nessun lock. */
    static float normalizeChannelParam (const ChannelParamSlot& slot, double real);

    // --- 32 "macro" parametri host INTERI, stesso disegno dei 64 float qui
    //     sopra ma senza skew/increment (sempre lineare, passo 1) - vedi IntHostParameter e
    //     IntParamSlot. Range nativo apvts fisso 0..intHostRangeMax (molti
    //     passi per una risoluzione di automazione decente), min/max/default
    //     REALI (interi) solo nello slot. Il valore spinto al canale Csound
    //     e' l'intero reale (denormalizeIntParam), non il valore nativo
    //     0..intHostRangeMax.
    static constexpr int numIntParams = 32;
    static constexpr int intHostRangeMax = 1000;

    struct IntParamSlot
    {
        juce::String channelName; // vuoto = non assegnato
        int minValue = 0;
        int maxValue = 127;
        int defaultValue = 0;
    };

    static juce::String getIntParamID (int index);

    IntParamSlot getIntParamSlot (int index) const;
    void setIntParamSlot (int index, const IntParamSlot& slot);

    /** Converte il normalizzato 0..1 (il "linguaggio" comune di getText/
        getValueForText/getDefaultValue per qualsiasi RangedAudioParameter)
        nel valore intero reale (min/max dello slot) da scrivere nel canale
        Csound. Funzione pura, nessun lock. */
    static int denormalizeIntParam (const IntParamSlot& slot, float normalized);

    /** Inversa di denormalizeIntParam. Funzione pura, nessun lock. */
    static float normalizeIntParam (const IntParamSlot& slot, double real);

    // --- 64 "macro" parametri host booleani (32 fino alla 1.0.4: gli
    //     step sequencer di Cabbage ne usano 48-64), stesso disegno dei parametri
    //     qui sopra (pool fisso, parametro apvts stabile, metadata reali
    //     solo nello slot) - vedi BoolHostParameter e BoolParamSlot. Il
    //     valore (0.0/1.0) viene spinto al canale Csound assegnato con
    //     csoundSetControlChannel, esattamente come i parametri float.
    static constexpr int numBoolParams = 64;

    struct BoolParamSlot
    {
        juce::String channelName; // vuoto = non assegnato
        bool defaultValue = false;
        // Momentary: 1 finche' e' premuto, 0 al rilascio (Cabbage
        // latched(0), CsoundQt latch off). Altrimenti Toggle (interruttore).
        bool momentary = false;
        // Facoltativa, stile CsoundQt: riga di score mandata quando il
        // bottone passa da 0 a 1 ("i 10 0 1"). Vuota = l'evento lo gestisce
        // il codice (stile Cabbage, vedi Copy Trigger Code).
        juce::String eventLine;
        // Facoltativa: riga mandata quando il bottone passa da 1 a 0
        // (rilascio / spegnimento), es. "i -10.1 0 0" per fermare la nota
        // tenuta "i 10.1 0 -1" partita con eventLine.
        juce::String eventOffLine;
        bool hasEvents() const noexcept { return eventLine.isNotEmpty() || eventOffLine.isNotEmpty(); }
        // Valore di partenza effettivo: INIT conta solo per Toggle (resta
        // memorizzato anche in Momentary, cosi' tornando a Toggle ritorna).
        bool startsOn() const noexcept { return defaultValue && ! momentary; }
    };

    static juce::String getBoolParamID (int index);

    BoolParamSlot getBoolParamSlot (int index) const;
    void setBoolParamSlot (int index, const BoolParamSlot& slot);

    // --- 16 "macro" parametri host a scelta multipla, stesso disegno dei
    //     float/bool qui sopra - vedi ChoiceHostParameter e ChoiceParamSlot.
    //     maxChoiceOptions e' il numero FISSO di opzioni che l'host vede per
    //     ciascuno di questi 16 parametri (deciso una volta per tutte, come
    //     numChannelParams/numBoolParams: un AudioParameterChoice non puo'
    //     cambiare il proprio numero di opzioni a runtime in modo affidabile
    //     su molti host) - le etichette VERE (fino a maxChoiceOptions,
    //     eventualmente meno se l'utente ne lascia alcune vuote, che
    //     ricadono su "Option N") vivono nello slot, non nel parametro
    //     apvts. L'indice selezionato e' 0-based OVUNQUE internamente
    //     (optionLabels, defaultIndex, ID del combobox nel Generic Editor)
    //     ma viene spinto al canale Csound assegnato con
    //     csoundSetControlChannel GIA' +1 (1..maxChoiceOptions, non
    //     0..maxChoiceOptions-1) - Cabbage stessa numera le opzioni del
    //     combobox a partire da 1 (vedi anche importCabbageParameters), e
    //     un .csd scritto per Cabbage ha gia' il codice Csound che si
    //     aspetta channel value 1..N: vedi il commento su
    //     pushChannelParametersToCsound nel .cpp.
    static constexpr int numChoiceParams = 16;
    static constexpr int maxChoiceOptions = 16; // esteso da 8 a 16 (richiesta esplicita)

    struct ChoiceParamSlot
    {
        juce::String channelName; // vuoto = non assegnato
        juce::StringArray optionLabels; // fino a maxChoiceOptions etichette; vuote = fallback "<unassigned>" (richiesta esplicita, vedi getChoiceOptionLabel)
        int defaultIndex = 0;
    };

    static juce::String getChoiceParamID (int index);

    /** Etichetta VERA dell'opzione "optionIndex" (0-based) dello slot, o
        "Option N" (1-based, per l'utente) se lasciata vuota/non impostata.
        Funzione pura, nessun lock. */
    static juce::String getChoiceOptionLabel (const ChoiceParamSlot& slot, int optionIndex);

    ChoiceParamSlot getChoiceParamSlot (int index) const;
    void setChoiceParamSlot (int index, const ChoiceParamSlot& slot);

private:
    // DEVE essere dichiarato (quindi costruito) PRIMA di apvts qui sotto:
    // l'ordine di inizializzazione dei membri segue l'ordine di
    // DICHIARAZIONE nella classe, non quello nella member-init-list del
    // costruttore (e non dipende da quale blocco public:/private: li
    // contiene). apvts costruisce i 16 ChannelHostParameter (vedi
    // createChannelParamLayout), e questi leggono channelParamSlots
    // tramite owner.getChannelParamSlot() non appena l'host/JUCE
    // interroga un parametro (es. per seminare il valore iniziale della
    // ValueTree, o REAPER che enumera i parametri all'istanziazione) - se
    // channelParamSlots fosse ancora dichiarato DOPO apvts (com'era prima),
    // durante quella finestra l'array non sarebbe ancora stato costruito:
    // leggerlo e' undefined behavior. Causa reale di un crash osservato in
    // Reaper (EXC_BAD_ACCESS su un indirizzo spazzatura dentro una
    // juce::String copiata da memoria non ancora costruita).
    std::array<ChannelParamSlot, (size_t) numChannelParams> channelParamSlots;
    mutable juce::CriticalSection channelParamSlotsLock;

    // Stesso identico ragionamento del commento sopra (ordine di
    // dichiarazione = ordine di costruzione): anche IntHostParameter/
    // BoolHostParameter/ChoiceHostParameter leggono il loro slot tramite
    // owner.getXxxParamSlot() non appena l'host li interroga durante la
    // costruzione di apvts, quindi anche questi array devono essere
    // dichiarati (= costruiti) prima.
    std::array<IntParamSlot, (size_t) numIntParams> intParamSlots;
    mutable juce::CriticalSection intParamSlotsLock;

    std::array<BoolParamSlot, (size_t) numBoolParams> boolParamSlots;
    mutable juce::CriticalSection boolParamSlotsLock;

    std::array<ChoiceParamSlot, (size_t) numChoiceParams> choiceParamSlots;
    mutable juce::CriticalSection choiceParamSlotsLock;

    // Snapshot dei VALORI dei parametri (vedi getNumParameterSnapshots piu'
    // sotto): albero "SNAPSHOTS" con figli "SNAPSHOT" (name) che contengono
    // un "P" (channel, type, value) per parametro assegnato - lo stesso
    // formato per nome canale dello stato del progetto. Fa parte della
    // STRUTTURA della sessione (buildParamsStructureTree), quindi finisce
    // nel .csd dentro <apeCsoundParams> e segue Undo/Redo e Save.
    juce::ValueTree parameterSnapshots { "SNAPSHOTS" };
    mutable juce::CriticalSection parameterSnapshotsLock;

public:
    // Parametri host (VST3/AU/Standalone): pubblico perche' l'editor dei
    // parametri (futuro) e PluginEditor devono poterci costruire sopra
    // Slider/SliderAttachment direttamente.
    juce::AudioProcessorValueTreeState apvts;

    CsoundAudioProcessor();
    ~CsoundAudioProcessor() override;

    /** Compila ed esegue un documento .csd completo (testo, non un path).
        Ferma prima l'esecuzione corrente, se presente.
        Va chiamata dal thread dei messaggi. */
    void compileAndStart (const juce::String& csdText);

    /** Pausa (bypass) di Csound, bottone accanto ad Apply: il motore non
        viene eseguito (il tempo di Csound si ferma) e l'ingresso passa
        all'uscita invariato. Ogni compileAndStart (Apply, Load...) la toglie:
        di default Csound suona sempre. */
    void setCsoundPaused (bool shouldBePaused) noexcept { csoundPaused.store (shouldBePaused); }

    /** Tastiera MIDI virtuale (CsoundVirtualKeyboard.h): le note suonate
        dalla UI entrano nel MIDI di processBlock, come quelle dell'host. */
    juce::MidiKeyboardState& getVirtualKeyboardState() noexcept { return virtualKeyboardState; }
    bool isCsoundPaused() const noexcept               { return csoundPaused.load(); }

    /** Ferma la performance in corso (se presente).
        Va chiamata dal thread dei messaggi. */
    void stopEngine();

    bool isEngineRunning() const noexcept { return ready.load(); }

    /** Live coding ("Evaluate", vedi la Guide): manda al motore IN CORSA un
        frammento di testo senza ricompilare tutto. Ogni riga che inizia
        con un'istruzione di score (i, f, e, t, a, s, q, d, b...) va alla
        coda degli eventi realtime (csoundEventString); tutto il resto e'
        codice d'orchestra compilato e fuso nel motore (csoundCompileOrc,
        async): un instr gia' esistente viene RIDEFINITO (le note attive
        finiscono con la vecchia versione), il codice globale e' valutato a
        i-time. Nulla di cio' tocca il testo dell'editor ne' il file: al
        prossimo Apply vale di nuovo solo quello che c'e' scritto.
        Thread dei messaggi. Ritorna false se il motore non e' in corsa. */
    bool evaluateCode (const juce::String& text);

    /** Pannello "Monitor" (vedi CsoundParameterMappingPanel): i canali di
        controllo/stringa che il codice SCRIVE (chnset -> flag
        CSOUND_OUTPUT_CHANNEL, o chn_k dichiarato in uscita) e che non sono
        ne' parametri ne' canali riservati dell'host. E' l'equivalente dei
        widget di sola lettura (meter, display, label) di CsoundQt/Cabbage:
        un "outvalue" convertito in chnset finisce qui invece che nel vuoto.
        Lista ricalcolata su richiesta (csoundListChannels, alloca: thread
        dei messaggi, ~1 Hz); i valori si leggono con readMonitorValue
        (puntatore diretto per i numeri, csoundGetStringChannel per le
        stringhe) a cadenza UI. */
    struct MonitorChannel
    {
        juce::String name;
        bool isString = false;
        bool hasHints = false;
        double hintMin = 0.0, hintMax = 1.0;
        juce::String attributes;      // 11o argomento di chn_k ("db spark group:Name"...), vedi CsoundMonitorLayout.h
        cs_float* valuePtr = nullptr; // numerico: letto direttamente; audio: inizio del buffer di ksmps campioni
        bool isAudio = false;         // chnset asig: mostrato come meter di picco in dB
    };
    std::vector<MonitorChannel> listMonitorChannels();

    // Scheda "Channels" (CsoundChannelsPanel): TUTTI i canali del motore,
    // classificati - vedi CsoundChannelDiagnostics.h.
    std::vector<csoundChannels::Info> listAllChannels();
    /** Valore corrente come testo: numero (k), testo (S), picco dell'ultimo
        ksmps (a), "-" per il resto. Message thread. */
    juce::String readChannelValueText (const csoundChannels::Info& info);
    /** "Map": crea un parametro per il canale nel primo slot libero del tipo
        (0 Float, 1 Int, 2 Bool, 3 Choice), range/default dagli hint di chn_k
        se ci sono, altrimenti 0..1 (Int 0..127) e il valore corrente.
        Ritorna false se non ci sono slot liberi o il nome e' gia' usato. */
    bool mapChannelToParameter (const juce::String& name, int kind);
    /** "Unmap": libera lo slot del parametro con quel nome (qualunque tipo).
        Ritorna false se non c'e'. */
    bool unmapChannelParameter (const juce::String& name);
private:
    juce::StringArray monitorIdentChannels;             // identChannel("...") del <Cabbage>, esclusi dal Monitor
    std::uint64_t monitorIdentChannelsGeneration = ~0ull;
public:
    // Identita' del motore per il pannello Monitor: generazione (non il
    // puntatore, che puo' ripetersi) + nullptr quando e' fermo.
    std::uint64_t getEngineIdentity() const noexcept { return activeCsound.load() != nullptr ? engineGeneration.load() : 0; }
    double readMonitorValue (const MonitorChannel& ch) const;

    /** CLIP dei meter audio del Monitor: il thread audio, dopo ogni ksmps,
        tiene il picco di campione (|x| / 0dbfs) dei canali audio indicati
        qui - un blocco letto ogni 50 ms dalla UI ne perderebbe quasi tutti.
        Al massimo kMaxAudioPeakWatches canali; engine: getEngineIdentity()
        dei puntatori (ignorati se il motore e' cambiato nel frattempo). */
    static constexpr int kMaxAudioPeakWatches = 16;
    void setAudioPeakWatches (const std::vector<cs_float*>& channelPtrs, std::uint64_t engine);
    /** Picco di campione dall'ultima chiamata (e lo azzera); -1 se il canale
        non e' sorvegliato. 1.0 = 0 dBFS. E' il valore del meter audio:
        un sinusoide di ampiezza 0dbfs legge 0 dB, ampiezza 0.5 legge -6 dB,
        a qualunque frequenza (anche 10 Hz). */
    float takeAudioPeak (const cs_float* channelPtr);
    juce::String readMonitorString (const MonitorChannel& ch) const;
    bool isReservedHostChannel (const juce::String& name) const;

    // Il testo CODICE = SOLO il blocco <CsoundSynthesizer>...</CsoundSynthesizer>
    // (richiesta esplicita: "filtrare tutto tranne <CsoundSynthesizer>"): e'
    // cio' che l'editor mostra e che viene compilato. Tutto cio' che nel
    // file sta PRIMA (es. una sezione <Cabbage>, commenti) o DOPO il blocco
    // (escluso il nostro <CsoundParams>) viene conservato a parte, verbatim,
    // e riscritto al suo posto da buildSessionTextFor() - vedi
    // setCsdCodeFromFullText(). Csound ignora comunque le sezioni che non
    // riconosce, quindi compilare il solo blocco e' equivalente.
    juce::String getCsdText() const;

    /** Valori dal vivo della vista Algorithm (come il mouse sopra un cavo in
        Max): le variabili locali di uno strumento IN ESECUZIONE, lette dal
        thread audio dopo ogni ksmps, senza ricompilare e senza fermare la
        performance; si legge l'istanza attiva piu' recente. Message thread;
        una nuova compilazione le toglie. */
    static constexpr int kMaxLiveVars = 256;   // strumenti grandi: tutte le variabili dei cavi
    static constexpr int kLiveScopeSize = 512;
    void setLiveVariables (const juce::String& instrName, const juce::StringArray& variables);
    void clearLiveVariables();
    /** k / i: il valore; a: il livello (rms del ksmps, 1 = 0dbfs). */
    float getLiveValue (int index) const noexcept;
    /** 'a', 'k', 'i' (0 = variabile non trovata o di altro tipo). */
    char getLiveRate (int index) const noexcept;
    /** false se in questo momento non suona nessuna nota dello strumento. */
    bool isLiveFound() const noexcept          { return liveFound.load(); }
    /** Listen: la variabile audio index al posto dell'uscita (-1 = nessuna). */
    void setLiveListen (int index) noexcept     { liveListenIndex.store (index); }
    int  getLiveListen() const noexcept        { return liveListenIndex.load(); }
    /** Oscilloscopio: ultimi campioni della variabile audio index (-1 = nessuna). */
    void setLiveScope (int index) noexcept      { liveScopeIndex.store (index); }
    void copyLiveScope (float* dest, int numSamples) const noexcept;

    /** Mappa dell'orchestra: quante note suona ogni strumento. Si contano
        (thread audio, ogni 8 ksmps) solo mentre la mappa e' aperta. */
    void setActiveNotesWanted (bool shouldCount) noexcept   { activeNotesWanted.store (shouldCount); }
    /** Message thread: note attive dello strumento (numero o nome). */
    int getActiveNotes (const juce::String& instrName) const;

    /** Codice + le parti del file fuori dal blocco <CsoundSynthesizer>
        (es. la sezione <Cabbage>, che in Cabbage sta PRIMA del blocco):
        per chi deve leggere anche i widget (vedi CsoundParameterGroups). */
    juce::String getCsdTextWithSurroundings() const;
    void setCsdText (const juce::String& text);

    // Divide un testo .csd completo (gia' SENZA <CsoundParams>) in
    // preambolo / blocco <CsoundSynthesizer> / coda e imposta csdText al
    // solo blocco, conservando preambolo e coda (vedi getCsdText). Se il
    // tag non c'e', tutto il testo e' "codice" e le due parti restano vuote.
    void setCsdCodeFromFullText (const juce::String& fullCode);

    // --- Bridge dei control channel, per collegare gli widget della GUI ---
    void   setControlChannel (const juce::String& channelName, double value);
    double getControlChannel (const juce::String& channelName) const;

    void addListener    (Listener* l) { listeners.add (l); }
    void removeListener (Listener* l) { listeners.remove (l); }

    /** Ultimi messaggi della console Csound (buffer circolare): un messaggio
        arriva anche se la UI del plugin e' chiusa (handleMessage lo salva
        qui comunque), quindi quando l'editor viene creato puo' richiamare
        questo metodo per recuperare la storia e non perdere nulla di quanto
        successo mentre la finestra era chiusa. */
    juce::StringArray getMessageHistory() const;

    /** Errori con numero di riga dell'ultima compilazione (e INIT/PERF
        ERROR successivi), solo message thread. L'editor li mostra come
        segni sulle righe del codice (CodeView::setErrorMarkers). */
    const juce::Array<CodeDiagnostic>& getCodeDiagnostics() const noexcept { return codeDiagnostics; }

    // Grafici di Csound per il pannello "Graphs" (vedi CsoundGraphs.h).
    CsoundGraphStore& getGraphStore() noexcept { return graphStore; }
    // "Mini-watch" delle ftable: rilegge le tabelle registrate nel pannello
    // Graphs e le ridisegna se il contenuto e' cambiato (message thread,
    // ~4 Hz, solo con il pannello visibile - vedi CsoundGraphStore::onLiveRefresh).
    void refreshFtableGraphs();

    /** Estrae gli errori con riga dal testo dei messaggi di Csound (pubblica
        e statica per poterla testare). Salta quelli dentro macro/#include:
        lì la riga non e' quella del file principale. */
    static juce::Array<CodeDiagnostic> parseCompileErrors (const juce::String& csoundOutput);

    /** Elenco completo degli opcode realmente registrati nell'istanza
        Csound in esecuzione (csoundNewOpcodeList - la stessa fonte che usa
        Csound stesso, quindi sempre completa e in sincrono con la versione
        collegata e con eventuali plugin caricati), usato da
        CsoundCodeEditor per help inline + autocompletamento. Ritorna un
        array vuoto se il motore non e' in esecuzione. Va chiamata dal
        thread dei messaggi. */
    juce::Array<CsoundLiveOpcodeInfo> getOpcodeSignatures() const;

    // --- juce::AudioProcessor ---
    const juce::String getName() const override;

    void prepareToPlay (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;
    bool isBusesLayoutSupported (const BusesLayout& layouts) const override;

    //==========================================================================
    // Canali audio. Default (followCsdChannels = false): Csound segue sempre
    // la traccia (--nchnls / --nchnls_i dai bus, che prevalgono anche su
    // nchnls/nchnls_i dichiarati nel .csd; min 2 in uscita perche' quasi
    // tutti i .csd usano "outs"), e prepareToPlay ricompila quando i canali
    // della traccia cambiano. Con followCsdChannels = true Csound usa
    // nchnls / nchnls_i DICHIARATI nel .csd, cosi' il codice gira identico
    // su qualunque traccia; processBlock adatta per canale e quelli in piu'
    // restano muti (se il .csd non li dichiara si usa la traccia). In
    // entrambi i casi una differenza tra .csd e DAW viene segnalata in console.
    void setFollowCsdChannels (bool shouldFollow);
    bool isFollowingCsdChannels() const noexcept { return followCsdChannels.load(); }

    // nchnls / nchnls_i dichiarati nel testo del .csd (0 = non dichiarato).
    static int parseDeclaredHeaderValue (const juce::String& csdText, const juce::String& name);
    static constexpr int kMaxBusChannels = 16;

    // App Group iOS (stesso valore di iosAppGroupsId nel .jucer): cartella
    // condivisa fra app Standalone ed estensione AUv3, vedi getBaseFolder().
    static constexpr const char* kIOSAppGroupId = "group.it.apeSoft.apeCsound.gr";
    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages) override;

    bool hasEditor() const override { return true; }
    juce::AudioProcessorEditor* createEditor() override;

    // Bus di Input (audio live, es. microfono) + bridge MIDI in/out verso
    // Csound: vedi compileAndStart() per csoundSetHostAudioIO/csoundSetHostMIDIIO.
    bool acceptsMidi() const override  { return true; }
    bool producesMidi() const override { return true; }
    double getTailLengthSeconds() const override { return 0.0; }

    int getNumPrograms() override                          { return 1; }
    int getCurrentProgram() override                       { return 0; }
    void setCurrentProgram (int) override                  {}
    const juce::String getProgramName (int) override       { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    // Persistenza dello stato nel progetto dell'host - NUOVA logica
    // (richiesta esplicita, in sostituzione del vecchio blob con codice +
    // struttura + apvts tutto dentro): lo stato contiene
    //
    //   <PluginState csd="FFTFreeze/FFTFreeze.csd" csdIsRelative="1"
    //                dirty="0" baseline="sha256..." fileModTime="...">
    //     <EmbeddedCsd> ...copia completa della SESSIONE .csd... </EmbeddedCsd>
    //     <P channel="Frame1" type="f" value="2"/>
    //     ...
    //   </PluginState>
    //
    //   - csd: path del file .csd collegato, RELATIVO alla cartella base
    //     (getBaseFolder(), ~/Documents/apeCsound) se il file sta li'
    //     dentro, altrimenti assoluto (csdIsRelative="0") come fallback;
    //     vuoto se la sessione non e' collegata a nessun file.
    //   - EmbeddedCsd: copia di SCORTA di cio' che il progetto suonava
    //     quando e' stato salvato - usata SOLO se il file non c'e' piu'.
    //   - P: i VALORI correnti dei parametri assegnati, per NOME CANALE (non
    //     per indice di slot) in unita' reali, cosi' sopravvivono a un
    //     riordino degli slot nel file. Un parametro presente nel file ma
    //     non nel progetto riparte dal suo default.
    //
    // La STRUTTURA dei parametri (min/max/default/skew/step/opzioni) NON e'
    // piu' nello stato: vive SOLO dentro il tag <CsoundParams> del .csd
    // (su disco, o nella copia incorporata), vedi saveSessionToFile/
    // buildSessionText().
    //
    // Modello (semplificato, richiesta esplicita: "e' troppo articolato"):
    // IL FILE E' LA VERITA', salvo modifiche non ancora salvate su file.
    // Ripristino (setStateInformation), SENZA MAI un dialogo modale:
    //   file esiste, sessione pulita al salvataggio -> il file da disco
    //   file esiste, sessione "•" al salvataggio    -> copia incorporata +
    //        bozza dell'editor (<EditorDraft>), "•" resta acceso - le
    //        modifiche non salvate su file non si perdono
    //   file mancante                  -> copia incorporata + avviso in editor
    //                                     ("file non trovato", Relocate/Save As)
    //   nessun path (istanza nuova)    -> template di default
    // Attributi aggiuntivi: dirty (stato "•"), baseline (hash della sessione
    // all'ultimo Save/Load) e fileModTime (data del file a quel momento), per
    // far ripartire "•" e il controllo "modificato da fuori" da dove erano.
    // L'esito e' esposto con isLinkedFileMissing() e notificato con
    // Listener::sessionStateRestored(). Un vecchio stato APE_CSOUND_STATE
    // (versioni precedenti) viene ancora letto, come sessione non collegata.
    void getStateInformation (juce::MemoryBlock& destData) override;
    void setStateInformation (const void* data, int sizeInBytes) override;

    // --- Sessione collegata a un file .csd -----------------------------
    // NON crea la cartella (punto 10: prima la creava a ogni salvataggio del
    // progetto): la crea solo il file chooser dell'editor, quando serve.
    // Cartella base FISSA per i path relativi: ~/Documents/apeCsound su
    // macOS (userDocumentsDirectory), la Documents dell'app su iOS (stessa
    // chiamata JUCE, dentro la sandbox - un App Group richiederebbe un
    // entitlement da aggiungere al progetto). Creata se manca.
    static juce::File getBaseFolder();

    /** Sessioni .csd dentro getBaseFolder():
          CSD/User      - le sessioni dell'utente (Save / Save As di default)
          CSD/Examples  - esempi di fabbrica (Cabbage, CsoundQt), estratti da
                          BinaryData::Examples_zip; apeCsound non scrive mai
                          in CSD/User.
        Nessuna di queste funzioni crea le cartelle. */
    static juce::File getCsdFolder();
    static juce::File getUserCsdFolder();
    static juce::File getExamplesFolder();

    /** Estrae gli esempi di fabbrica in getExamplesFolder(). overwrite =
        false: i file gia' presenti (magari modificati) restano. Restituisce
        false se l'estrazione fallisce. Thread dei messaggi. */
    static bool installExamples (bool overwrite);

    /** Al primo avvio (o quando cambia kExamplesVersion) estrae gli esempi
        senza sovrascrivere nulla. Una volta per processo, thread dei messaggi. */
    static void ensureExamplesInstalled();

    /** Cartella dei campioni audio: getBaseFolder()/SSDIR (macOS:
        ~/Documents/apeCsound/SSDIR; iOS: container dell'App Group, condiviso
        fra app e AUv3). Creata se non esiste. compileAndStart la passa a
        Csound come SSDIR (lettura: diskin, soundin, GEN01...) e SFDIR
        (file audio scritti), cosi' "loop.wav" si trova senza percorso. */
    static juce::File getSamplesFolder();

    /** Cartella dei file audio SCRITTI da Csound (fout, -o file...):
        getBaseFolder()/SFDIR, creata se non esiste. Passata come SFDIR se in
        Config non e' stata scelta un'altra "Output Files Folder". */
    static juce::File getOutputFilesFolder();

    /** Preferenze dell'UTENTE (non del progetto), condivise da tutte le
        istanze: ~/Library/Application Support/apeCsound/apeCsound.settings
        su macOS. Le usa anche l'editor (tema, font, sintassi). */
    static juce::PropertiesFile& getUserSettings();

    // Cartelle scelte dall'utente in Config (solo desktop), lette a ogni
    // compilazione - vedi compileAndStart:
    //   kExtraSamplesFolderKey: aggiunta in coda a SSDIR (--env:SSDIR+=...)
    //   kOutputFilesFolderKey:  cartella dei file audio scritti (SFDIR) al
    //                           posto di apeCsound/SFDIR
    //   kExtraAnalysisFolderKey: aggiunta in coda a SADIR (file di analisi)
    //   kExtraIncludeFolderKey:  aggiunta in coda a INCDIR (#include)
    static constexpr const char* kExtraSamplesFolderKey  = "extraSamplesFolder";
    static constexpr const char* kOutputFilesFolderKey   = "outputFilesFolder";
    static constexpr const char* kExtraAnalysisFolderKey = "extraAnalysisFolder"; // SADIR +=
    static constexpr const char* kExtraIncludeFolderKey  = "extraIncludeFolder";  // INCDIR +=

    /** Sottocartella fissa di getBaseFolder() per una variabile di Csound
        ("SSDIR", "SFDIR", "SADIR", "INCDIR"), creata se non esiste. */
    static juce::File getCsoundFolder (const juce::String& envName);

    /** Cartella salvata sotto 'key', altrimenti File{}. Desktop: solo se
        assoluta ed esistente. iOS: solo se c'e' anche il bookmark del picker
        (la cartella e' fuori dalla sandbox: senza accesso aperto non si puo'
        nemmeno verificare che esista - vedi openUserFolder). */
    static juce::File getUserFolderSetting (const char* key);

    /** Salva (o, con File{}, rimuove) la cartella scelta in Config. iOS:
        anche il bookmark security-scoped della URL del picker (base64 sotto
        key + "Bookmark"), senza il quale la cartella non e' accessibile in
        una sessione successiva. */
    static void setUserFolderSetting (const char* key, const juce::File& folder,
                                      const juce::MemoryBlock& bookmark = {});

    // File .csd a cui la sessione e' collegata (Save sovrascrive QUESTO,
    // vedi CsoundAudioProcessorEditor::performSaveLinked) - juce::File{}
    // = non collegata (istanza nuova, Initialize Session, vecchio stato).
    // Impostato da saveSessionToFile/loadSessionFromFile/setStateInformation,
    // o esplicitamente da setLinkedCsdFile ("Relink" dall'avviso).
    juce::File getLinkedCsdFile() const;
    void setLinkedCsdFile (const juce::File& file);

    // iOS: bookmark "security-scoped" del file scelto con il document picker
    // (vedi SecurityScopedFile.h). Da impostare PRIMA di qualunque lettura/
    // scrittura di quel file (l'editor lo fa nel callback del FileChooser);
    // ogni operazione su file del processor apre l'accesso con
    // accessFile(). Salvato nello stato del progetto ("csdBookmark") e
    // rinnovato quando il sistema lo segnala come stale. No-op su macOS.
    void setFileBookmark (const juce::File& file, const juce::MemoryBlock& bookmark);

    // URL restituita dal FileChooser (con il bookmark agganciato da JUCE):
    // usata COSI' COM'E' per createInputStream/createOutputStream, come fa
    // NP2 (PresetService::importPreset/exportPreset). Estrae anche il
    // bookmark per la persistenza (setFileBookmark).
    void setFileURL (const juce::File& file, const juce::URL& url);
    std::unique_ptr<SecurityScopedFile::ScopedAccess> accessFile (const juce::File& file) const;

    // Cartelle di Config (SSDIR/SADIR/INCDIR extra, SFDIR) per il motore
    // corrente. Desktop: getUserFolderSetting. iOS: risolve il bookmark e
    // APRE l'accesso security-scoped, tenuto aperto (folderAccess) finche'
    // il motore gira - Csound legge/scrive con fopen sui path, fuori dal
    // controllo di JUCE. File{} se non impostata o non accessibile (con un
    // avviso in console).
    juce::File openUserFolder (const char* key);
    std::vector<std::unique_ptr<SecurityScopedFile::ScopedAccess>> folderAccess;
    juce::URL makeFileURL (const juce::File& file) const; // URL con bookmark per createInput/OutputStream
    bool isSessionLinked() const { return getLinkedCsdFile() != juce::File{}; }

    // Path come viene scritto nello stato (relativo alla base se possibile)
    // - per i messaggi in consolle/avviso.
    juce::String getLinkedCsdDisplayPath() const;

    // Testo COMPLETO della sessione come lo scriverebbe saveSessionToFile:
    // codice (getCsdText()) + "\n\n<CsoundParams>" + struttura + "</CsoundParams>".
    // E' anche cio' che viene incorporato nello stato e di cui si calcola
    // l'hash. Non const per lo stesso motivo di buildParamsStructureTree.
    juce::String buildSessionText();

    // Stessa cosa, ma con un codice passato dal chiamante al posto di
    // getCsdText(): l'editor la usa con il testo ATTUALE del document (anche
    // non ancora applicato) per confrontarlo col file su disco.
    juce::String buildSessionTextFor (const juce::String& codeText);

    // Hash della sessione (buildSessionText()) com'era subito DOPO l'ultimo
    // Save/Load/ripristino riuscito - la "baseline" rispetto a cui l'editor
    // decide se la sessione e' stata modificata (codice o struttura dei
    // parametri). Le modifiche ESTERNE al file si rilevano invece con la
    // data di modifica (hasLinkedFileChangedOnDisk), non col contenuto.
    juce::String getSessionBaselineHash() const;

    // Carica una sessione da TESTO (stesso formato di un file .csd salvato
    // da questo plugin, o un .csd "normale"/Cabbage) - corpo ex
    // loadSessionFromFile, che ora legge il file e delega qui. NON tocca il
    // collegamento al file.
    bool loadSessionFromText (const juce::String& fullText);

    // SHA-256 esadecimale di un testo (juce::SHA256) - usato per hash nello
    // stato e per il confronto disco/progetto.
    static juce::String computeTextHash (const juce::String& text);

    // Legge un .csd da disco normalizzando i fine riga a "\n" (CRLF/CR ->
    // LF): e' la forma in cui il testo vive in memoria, viene hashato e
    // viene riscritto da saveSessionToFile - cosi' un file scritto da
    // Windows/altri editor non risulta "diverso" solo per i fine riga.
    // Usarla OVUNQUE si legge un .csd per confrontarlo (performSaveLinked).
    juce::String readSessionFile (const juce::File& file); // non piu' static ne' const: passa da accessFile() (bookmark iOS) e scrive diagnostica in console

    // true se l'ultimo ripristino ha trovato un path ma NON il file: e' in
    // uso la copia incorporata, e l'editor mostra l'unico avviso previsto
    // ("file non trovato" + Save As, che ricrea il file e azzera questo
    // flag tramite saveSessionToFile). Azzerato anche da Load/Initialize.
    bool isLinkedFileMissing() const;

    // true se il file collegato risulta modificato DA FUORI dopo l'ultimo
    // Save/Load/ripristino: confronto della DATA DI MODIFICA del file (non
    // del contenuto - BUG corretto: l'hash del contenuto risentiva di fine
    // riga/codifica e poteva differire anche senza alcuna modifica esterna,
    // facendo chiedere "sovrascrivere?" a ogni Save). E' la stessa tecnica
    // di qualunque editor di testo. performSaveLinked lo usa per l'unica
    // conferma rimasta prima di sovrascrivere.
    bool hasLinkedFileChangedOnDisk() const;

    // Persistenza ESPLICITA su file, indipendente dal progetto della DAW
    // (getStateInformation/setStateInformation sopra restano l'unico modo
    // con cui l'host salva/ripristina lo stato automaticamente, ma quello
    // stato vive solo DENTRO il progetto: rimuovendo il plugin dalla
    // traccia, o il progetto stesso, codice e mapping dei parametri
    // andrebbero persi senza nessuna copia indipendente).
    //
    // Il file scritto e' un .csd VERO E VALIDO - lo stesso testo che
    // getCsdText() ritorna, apribile/eseguibile anche fuori da questo
    // plugin (Csound stesso, un editor di testo, un altro host) - non un
    // formato proprietario/binario. Il mapping dei 64 parametri (nome
    // canale/range/skew/increment/default per slot) viene scritto in APPENDICE, dopo
    // il codice, dentro un tag <CsoundParams>...</CsoundParams>
    // creato apposta: Csound analizza un .csd cercando i tag <CsOptions>/
    // <CsInstruments>/<CsScore> per nome, quindi ignora senza problemi
    // qualunque tag sconosciuto dopo </CsoundSynthesizer> - il file resta
    // un .csd legittimo anche per chi non ha questo plugin, semplicemente
    // senza il mapping dei parametri. Vedi saveSessionToFile/
    // loadSessionFromFile in PluginProcessor.cpp per il formato esatto.
    // codeText: il codice da scrivere. L'editor passa il testo ATTUALE del
    // suo document (anche se non ancora applicato con Apply) - BUG corretto:
    // prima si scriveva getCsdText(), cioe' l'ultimo codice COMPILATO, quindi
    // dopo un Save con modifiche non applicate il file non conteneva le
    // modifiche e l'indicatore restava "unsaved changes". Il testo in
    // esecuzione (getCsdText()) NON viene toccato: Apply resta l'unico modo
    // per compilare.
    bool saveSessionToFile (const juce::File& file, const juce::String& codeText);
    bool loadSessionFromFile (const juce::File& file);

    // "Initialize Session" del menu hamburger (richiesta esplicita: "pulisce
    // tutto e carica il CSD hard coded") - stesso spirito di
    // loadSessionFromFile, ma senza un file: svuota la mappatura dei 4 tipi
    // di parametro (resetAllParameterSlots(), IDENTICO comportamento di
    // "Remove Parameters") e sostituisce il codice con defaultCsdText()
    // (lo stesso testo usato per il primissimo avvio del plugin, prima di
    // qualunque sessione salvata/caricata - vedi il costruttore). NON
    // tocca il documento dell'editor di codice (quello e' testo UI, vive
    // solo in CsoundAudioProcessorEditor): il chiamante (vedi
    // CsoundAudioProcessorEditor::performInitializeSession()) deve ancora
    // rileggere getCsdText() e aggiornare document/parameterPanel, come fa
    // gia' dopo loadSessionFromFile.
    void initializeSession (bool useTemplate = true);
    /** Versione della libreria Csound REALMENTE linkata (csoundGetVersion
        della .a statica) + precisione dei campioni (csoundGetSizeOfMYFLT),
        es. "7.0.0 (double samples)". */
    static juce::String getCsoundVersionString();

    /** Righe del banner che il motore stampa all'avvio ("Csound version
        7.0.0 (double samples) Oct 9 2026", "[commit: abc123]"): data di
        build e commit della libreria, catturate dal message callback.
        Vuoto finche' il motore non e' mai partito. */
    juce::String getCsoundBuildInfo() const;

    /** Scheletro .csd minimo (header + sezioni vuote), per
        "Init Session Clear": nessun parametro, nessuno strumento. */
    static juce::String emptyCsdText();

    // --- Bozza dell'editor ---------------------------------------------
    // Il testo che l'utente vede nell'editor di codice, anche NON ancora
    // applicato con Apply (BUG corretto: prima viveva SOLO nel document
    // dell'editor, quindi chiudere la finestra del plugin o salvare il
    // progetto della DAW perdeva ogni modifica non applicata). L'editor la
    // aggiorna a ogni modifica del document; alla (ri)apertura la rilegge con
    // getEditorDraft(). Azzerata a ogni caricamento di codice (Load,
    // ripristino, Initialize - vedi setCsdCodeFromFullText): da li'
    // getEditorDraft() torna a coincidere con getCsdText().
    void setEditorDraft (const juce::String& code);
    juce::String getEditorDraft() const;

    // true se la sessione com'e' ADESSO (bozza dell'editor + struttura dei
    // parametri) differisce dall'ultimo Save/Load, oppure non e' collegata a
    // nessun file, oppure il file collegato non si trova. Unica fonte per
    // il "•" nella toolbar, per il dialogo di Load CSD e per l'attributo
    // "dirty" nello stato del progetto (vedi getStateInformation).
    bool isSessionDirty();

    // Scollega la sessione da qualunque file (diventa "Untitled"): usata da
    // Initialize Session e dall'import di un .csd incollato nell'editor.
    void unlinkSession();

    // Riporta il VALORE di ogni parametro assegnato al suo default/init
    // (slot.defaultValue/defaultIndex) via setValueNotifyingHost - chiamata
    // a ogni caricamento di una struttura (Load CSD, incolla, ripristino;
    // in quest'ultimo i valori salvati nel progetto vengono riapplicati
    // subito dopo) e dalla voce "Reset to INIT Values" del pannello. BUG
    // corretto: prima un Load lasciava i valori normalizzati del CSD
    // precedente sugli slot, rimappati sui range nuovi.
    void resetParameterValuesToDefaults();
    /** Come sopra, per UN solo parametro (kind 0..3 = Float/Int/Bool/Choice). */
    void resetParameterValueToDefault (int kind, int index);

    /** Valore casuale nel range del parametro (Float: uniforme sulla corsa
        normalizzata, quindi segue lo skew; Int: intero nel range; Bool:
        0/1; Choice: una delle opzioni). randomizeAllParameterValues: tutti
        quelli assegnati. Come il reset, solo VALORI (nessun Undo). */
    void randomizeParameterValue (int kind, int index);
    void randomizeAllParameterValues();

    /** true se 'name' e' gia' il canale di un ALTRO parametro assegnato
        (qualunque tipo). kind 0..3 = Float/Int/Bool/Choice e index
        identificano il parametro da escludere dal confronto. */
    bool isChannelNameUsedElsewhere (const juce::String& name, int kind, int index) const;

    //==========================================================================
    // Snapshot dei valori dei parametri (bottone a destra nella title bar del
    // pannello Parametri). Ogni snapshot e' un nome + i valori CORRENTI di
    // tutti i parametri assegnati, per nome canale: richiamarlo riporta i
    // parametri a quei valori (slider, host, automazione - come
    // resetParameterValuesToDefaults). L'elenco e' salvato nel .csd (dentro
    // <apeCsoundParams>) e nel progetto della DAW (copia incorporata).
    // Add/overwrite/rename/remove modificano la struttura della sessione
    // (indicatore "•", Undo dal pannello); recall tocca solo i VALORI, che
    // restano affidati alla DAW (nessun Undo, come per gli slider).
    int getNumParameterSnapshots() const;
    juce::String getParameterSnapshotName (int index) const;
    juce::ValueTree getParameterSnapshotsTree() const;             // copia (per Undo)
    void setParameterSnapshotsTree (const juce::ValueTree& tree);  // per Undo / Load
    int  addParameterSnapshot (const juce::String& name);          // valori correnti; ritorna l'indice
    void overwriteParameterSnapshot (int index);                   // valori correnti nello snapshot esistente
    void renameParameterSnapshot (int index, const juce::String& name);
    void removeParameterSnapshot (int index);
    bool recallParameterSnapshot (int index);
    /** Nome libero "Snapshot N" (N = primo numero non usato). */
    juce::String makeUniqueSnapshotName (const juce::String& base = "Snapshot") const;

    /** Valori correnti di tutti i parametri assegnati come albero "SNAPSHOT"
        (figli "P": channel, type f/i/b/c, value in unita' reali). */
    juce::ValueTree captureParameterValuesTree() const;
    /** Applica i valori di un albero "SNAPSHOT" (vedi sopra): i parametri
        non presenti nell'albero NON vengono toccati. */
    void applyParameterValuesTree (const juce::ValueTree& values);

    // true se al ripristino dal progetto la sessione era "•" (modifiche non
    // salvate su file): la Relocate... la usa per chiedere conferma prima di
    // sostituire un contenuto che non esiste su nessun file. Azzerata da
    // Save/Load/Initialize/unlink.
    bool wasRestoredDirty() const;

    // Istantanea di tutto cio' che un caricamento di sessione (Load CSD,
    // Initialize, incolla, Relocate) cambia OLTRE al testo dell'editor - per
    // renderlo annullabile come UN solo passo coerente (BUG corretto:
    // l'undo ripristinava solo il testo, lasciando collegamento al file e
    // struttura dei parametri quelli nuovi). Esclusi di proposito: il
    // codice in esecuzione (l'undo non ricompila: Apply resta all'utente,
    // bordo rosso) e i VALORI dei parametri (gestiti dalla DAW, mai nella
    // cronologia del plugin).
    struct SessionSnapshot
    {
        juce::ValueTree structure;
        juce::String preamble, postamble;
        juce::File linkedFile;
        juce::Time linkedModTime;
        juce::String baselineHash;
        bool fileMissing = false;
        bool restoredDirty = false;

        // Valori normalizzati 0..1 di TUTTI i parametri dei 4 pool, nello
        // stesso ordine (Float, Int, Bool, Choice): servono SOLO all'undo/redo
        // di una sostituzione di sessione (BUG corretto: annullare un Load
        // lasciava sui parametri i default del file appena annullato). Le
        // modifiche ai valori dal pannello/DAW restano fuori dalla cronologia.
        std::vector<float> values;
    };

    // Tace i riepiloghi "--- Cabbage/CsoundQt import: ... ---" in consolle
    // (usato dai test unitari, che importano csd sintetici).
    bool quietImportMessages = false;

    SessionSnapshot captureSessionSnapshot();
    void restoreSessionSnapshot (const SessionSnapshot& snapshot);

    // --- Cronologia di undo e documento del codice ----------------------
    // Vivono nel PROCESSOR, non nell'editor (BUG corretto, richiesta
    // esplicita: "quando chiudo l'editor del plugin e lo riapro, l'undo
    // history si perde" - prima erano membri dell'editor, distrutti alla
    // chiusura della finestra). L'editor li usa per riferimento. Da usare
    // SOLO sul message thread (juce::CodeDocument non e' thread-safe): per le
    // letture da altri thread c'e' la bozza (getEditorDraft).
    juce::CodeDocument& getCodeDocument()     { return codeDocument; }
    juce::UndoManager&  getSessionUndoManager() { return sessionUndoManager; }

    // Guardia di rientranza del ponte document -> cronologia condivisa (vedi
    // CsoundAudioProcessorEditor::bridgeCodeEditIntoSharedUndo): vive qui
    // perche' le azioni in cronologia la referenziano anche a editor chiuso.
    bool& getCodeUndoGuard() { return codeUndoGuard; }
    // Dopo un undo / redo del codice: mostra il punto cambiato nell'editor
    // APERTO (impostata dall'editor, vuota quando e' chiuso). Le azioni della
    // cronologia vivono nel processor e possono sopravvivere all'editor che
    // le ha create: chiamano questa, mai l'editor direttamente.
    std::function<void()>& getCodeUndoReveal() { return codeUndoReveal; }

    // Vedi Listener::sessionEditedByUndoRedo. Solo message thread.
    void notifySessionEditedByUndoRedo (bool structureReplaced);

    // true (una volta sola) se dall'ultima apertura dell'editor la sessione
    // e' stata sostituita dall'host (setStateInformation) o se e' la prima
    // apertura: l'editor deve ricaricare il documento dalla bozza e azzerare
    // la cronologia. Altrimenti documento e cronologia restano quelli di
    // prima della chiusura.
    bool consumeDocumentResyncRequest() { return documentResyncRequested.exchange (false); }

    // Hash della sessione (bozza + struttura) subito dopo l'ultimo
    // ripristino dal progetto: Relocate... lo confronta con lo stato attuale
    // per sapere se ci sono modifiche fatte DOPO il ripristino. Nel
    // processor (non nell'editor) cosi' sopravvive alla chiusura della finestra.
    juce::String getRestoredSessionHash() const;

private:
    // Corpo di loadSessionFromText SENZA il reset dei valori ai default
    // (vedi resetParameterValuesToDefaults): carica struttura + codice.
    bool loadSessionStructureAndCode (const juce::String& fullText);

    // Applica SOLO la struttura dei parametri (slot) da un ValueTree prodotto
    // da buildParamsStructureTree - usata da restoreStateFromTree e da
    // restoreSessionSnapshot.
    void applyParamsStructureTree (const juce::ValueTree& state);
    /** Costruisce il juce::ValueTree con la SOLA STRUTTURA dei parametri
        (metadata dei 64 slot: nome canale/range/skew/increment/default/
        opzioni) - e' cio' che finisce nel tag <CsoundParams> del .csd (vedi
        buildSessionText()). Niente apvts ne' testo del codice: i VALORI
        vivono nello stato del progetto per nome canale (getStateInformation),
        il codice e' scritto in chiaro prima del tag. */
    juce::ValueTree buildParamsStructureTree();

    /** Applica un juce::ValueTree prodotto da buildParamsStructureTree (o da
        una versione precedente del plugin, che includeva anche un figlio
        PARAMETERS di apvts: se c'e' viene ancora applicato, per compatibilita')
        ai 64 slot, e imposta il testo del codice. csdTextToRestore e' il
        testo LETTERALE che precede il tag <CsoundParams>, che resta la fonte
        di verita' per il codice anche se qualcuno modifica il .csd a mano
        senza toccare il tag. Ricompila subito se il motore e' gia' in
        esecuzione (vedi scheduleRecompileAfterRestore). */
    void restoreStateFromTree (const juce::ValueTree& state, const juce::String& csdTextToRestore);

    // Coda della logica di ripristino: segna pendingStateRestore e, se il
    // motore e' gia' in esecuzione, ricompila subito (via callAsync) il
    // testo appena ripristinato - vedi il commento esteso nel .cpp.
    void scheduleRecompileAfterRestore (const juce::String& restoredCsd);

    // Parte di prepareToPlay che compila (message thread). Se prepareToPlay
    // arriva da un thread dell'host (AUv3: JuceAudioUnitv3::init e
    // allocateRenderResources su una coda XPC) viene rimandata qui con
    // callAsync; prepareCompileQueued evita di accodarne piu' di una.
    void startEngineFromPrepare();
    std::atomic<bool> prepareCompileQueued { false };

    // Imposta in UN solo passaggio il valore di ogni parametro assegnato:
    // quello salvato nel progetto (<P channel type value/>, per nome canale)
    // se c'e', altrimenti il default dello slot. Va chiamata DOPO che la
    // struttura e' stata ripristinata. Sostituisce "reset ai default + valori
    // salvati", che notificava l'host due volte per parametro (punto 7).
    void applyRestoredValues (const juce::XmlElement& pluginStateXml);
    // Logica comune a applyRestoredValues e applyParameterValuesTree: chiave
    // "type:channel" -> valore reale. fallbackToDefault: i parametri assenti
    // vanno al default dello slot (stato del progetto) o restano com'erano
    // (snapshot).
    void pushParameterValues (const std::map<juce::String, double>& saved, bool fallbackToDefault);

    // Svuota TUTTI gli slot Float/Int/Bool/Choice (channelName tornato
    // vuoto = non assegnato, come un plugin appena istanziato) - chiamata
    // da loadSessionFromFile PRIMA di qualunque altra cosa, incondizionata:
    // il nuovo .csd potrebbe non definire nessun parametro (un .csd
    // "normale" scritto a mano, senza <CsoundParams> ne' <Cabbage>),
    // quindi senza questo reset preventivo i mapping della sessione
    // PRECEDENTE resterebbero appesi a canali che il nuovo file magari non
    // usa nemmeno piu'. I rami che DEFINISCONO davvero dei parametri
    // (restoreStateFromTree, importCabbageParameters) sovrascrivono questi
    // slot vuoti con quelli veri subito dopo - il reset qui e' quindi
    // ridondante ma innocuo in quei casi, e l'unica protezione nel caso
    // "nessun parametro nel file".
    void resetAllParameterSlots();

    // Import automatico dei parametri da un .csd Cabbage "allo stato
    // brado" - chiamato da loadSessionFromFile quando il file contiene un
    // tag <Cabbage> ma NON il nostro <CsoundParams> (cioe' non e' mai
    // stato salvato da questo plugin): legge le dichiarazioni dei widget
    // Cabbage dentro quel tag e popola i 16 slot Float, i 16 Bool e i 16
    // Choice leggendo channel()/range()/value()/text(), cosi' l'utente non
    // deve reimpostare ogni canale a mano. Mappatura:
    //   hslider/vslider/rslider/nslider -> 1 slot Float
    //     channel("nome"), range(min, max, default, skew, increment)
    //   vrange/hrange                   -> 2 slot Float (stesso min/max/
    //     skew/increment, default separati)
    //     channel("nomeA", "nomeB"), range(min, max, defaultA:defaultB, skew, increment)
    //   xypad                           -> 2 slot Float (uno per asse,
    //     min/max/default INDIPENDENTI per asse - niente sintassi "A:B" qui,
    //     ciascun asse ha gia' il proprio range(); skew/increment NON sono
    //     esposti da questo widget in Cabbage, fissi a 1.0/0.001 per
    //     entrambi gli assi, mai letti dalla riga)
    //     channel("nomeX", "nomeY"), rangeX(minX, maxX, defaultX), rangeY(minY, maxY, defaultY)
    //   encoder (endless encoder)       -> 1 slot Float, min/max da due
    //     proprieta' SEPARATE (non range()); default non esposto da questo
    //     widget in Cabbage - assunto uguale a min; skew/increment fissi a
    //     1.0/0.001 come xypad sopra, mai letti dalla riga
    //     channel("nome"), min(min), max(max)
    //   checkbox, button                -> 1 slot Bool
    //     channel("nome"), value(0 o 1)  (button: latched o momentaneo, sempre Bool)
    //   combobox                        -> 1 slot Choice
    //     channel("nome"), text("A", "B", ...), value(n) con n da 1 -> defaultIndex n-1
    //   listbox                         -> nessun parametro (ignorato)
    // Resetta PRIMA tutti gli slot Float/Bool/Choice (un nuovo import
    // rimpiazza la mappatura precedente, non la somma) - gli slot Int non
    // sono toccati (Cabbage non ha un equivalente diretto nella tabella
    // sopra). Ritorna false se non e' stato trovato nessun tag <Cabbage>.
    bool importCabbageParameters (const juce::String& csdText);

    // Import automatico dai widget di CsoundQt (stesso spirito di
    // importCabbageParameters sopra) - chiamato da loadSessionStructureAndCode
    // quando il file non ha <apeCsoundParams> ne' <Cabbage> ma ha un pannello
    // <bsbPanel> (scritto da CsoundQt DOPO </CsoundSynthesizer>). Ogni
    // <bsbObject type="..."> dentro il pannello diventa uno o piu' slot;
    // tag verificati sul codice di CsoundQt (getWidgetXmlText() di ciascun
    // widget e WidgetLayout::newXmlWidget, ramo develop):
    //   BSBVSlider / BSBHSlider / BSBSlider / BSBKnob -> 1 slot Float
    //     objectName, minimum, maximum, value, resolution (-1 = nessuna ->
    //     0.001; knob integerMode -> 1), mode "exp" -> skew dal punto medio
    //   BSBSpinBox / BSBScrollNumber                  -> 1 slot Float
    //     objectName, minimum, maximum, value, resolution (= step); skew 1
    //     (range di default +-1e12 limitato a +-10000)
    //   BSBController (xy pad / meter)                -> fino a 2 slot Float
    //     X: objectName,  xMin, xMax, xValue
    //     Y: objectName2, yMin, yMax, yValue          (skew 1, step 0.001)
    //     un asse con nome canale vuoto viene saltato
    //   BSBCheckBox                                    -> 1 slot Bool
    //     objectName, selected, pressedValue (se != 1 -> Float {0, v})
    //   BSBButton type "value"/"pictvalue"             -> 1 slot Bool
    //     objectName, latched, pressedValue (come la checkbox); i bottoni
    //     "event"/"pictevent"/"pict" e i canali "_Browse*" sono ignorati
    //   BSBDropdown                                    -> 1 slot Choice
    //     objectName, bsbDropdownItemList/bsbDropdownItem/name (max 16),
    //     selectedIndex (CsoundQt manda l'INDICE sul canale, non "value")
    // Gli altri tipi (label, display, line edit, graph, scope...) sono ignorati.
    // Un nome canale gia' usato da un widget precedente viene saltato (in
    // CsoundQt piu' widget possono condividere un canale, qui creerebbero
    // due parametri DAW in conflitto sullo stesso chnget). Ritorna false se
    // non c'e' nessun <bsbPanel> o se non e' XML valido.
    bool importCsoundQtParameters (const juce::String& csdText);

    // Costruisce il layout COMPLETO di apvts: i 16 parametri float (vedi
    // ChannelHostParameter), i 16 interi (IntHostParameter), i 16 booleani
    // (BoolHostParameter) e i 16 a scelta multipla (ChoiceHostParameter), in
    // quest'ordine (Float, Int, Bool, Choice - lo stesso ordine delle tab
    // nell'editor dei parametri). Non puo' essere static: ognuno di questi
    // tiene un riferimento all'owner (per leggere lo slot corrente in
    // getName/getText - vedi sopra), quindi serve *this.
    juce::AudioProcessorValueTreeState::ParameterLayout createChannelParamLayout();

    // Spinge verso Csound (csoundSetControlChannel) il valore denormalizzato
    // di tutti gli slot assegnati a un canale: chiamata una volta per
    // blocco audio, PRIMA del ciclo a ksmps in processBlock(). Gira quindi
    // sul thread audio: channelParamSlotsLock e' un compromesso pragmatico
    // (stesso stile di messageHistoryLock/csdTextLock altrove in questo
    // file) - una sezione critica breve, niente I/O dentro, accettabile per
    // ora; una coda lock-free resta l'upgrade naturale se servissero
    // garanzie real-time piu' rigorose.
    void pushChannelParametersToCsound (CSOUND* cs);

    // Canali riservati del TRASPORTO dell'host (stessi nomi di Cabbage, cosi'
    // un csd scritto per Cabbage li legge senza modifiche): HOST_BPM,
    // IS_PLAYING, IS_RECORDING, TIME_IN_SECONDS, TIME_IN_SAMPLES,
    // HOST_PPQ_POS, HOST_PPQ_BAR_START, TIME_SIG_NUM, TIME_SIG_DENOM -
    // scritti una volta per blocco da processBlock() leggendo
    // getPlayHead(). Puntatori ai canali risolti UNA volta per istanza di
    // motore (csoundGetChannelPtr, che li crea se non esistono) e poi
    // scritti direttamente: niente lookup per nome ne' allocazioni nel
    // ciclo audio. Senza playhead (standalone, host senza trasporto) i
    // canali restano a 0 tranne HOST_BPM = 120.
    struct HostTransportChannels
    {
        CSOUND* resolvedFor = nullptr;
        cs_float* bpm = nullptr; cs_float* playing = nullptr; cs_float* recording = nullptr;
        cs_float* seconds = nullptr; cs_float* samples = nullptr; cs_float* ppq = nullptr;
        cs_float* ppqBar = nullptr; cs_float* sigNum = nullptr; cs_float* sigDenom = nullptr;
    };
    HostTransportChannels transportChannels;
    void resolveHostTransportChannels (CSOUND* cs); // all'avvio del motore (thread messaggi)
    void pushHostTransportToCsound (CSOUND* cs);    // processBlock

    // Dopo ogni compilazione: avvisa in console se il nome di un parametro e'
    // usato nel codice anche come canale AUDIO (chnget/chnset/chnmix con
    // variabili a, chn_a). I canali dei parametri sono di controllo (k) e un
    // canale Csound ha un solo tipo: Csound rifiuta l'uso audio con
    // "channel already exists with an incompatible type".
    void warnAudioChannelConflicts (const juce::String& csdText);

    // Dopo ogni compilazione: avvisa se il codice usa gli opcode di I/O a
    // numero di canali FISSO (outs/ins = 2, out = 1, outq/inq = 4, outh/inh
    // = 6, outo/ino = 8, outx/inx = 16) quando la traccia ha un numero
    // diverso di canali: con nchnls che segue la traccia, "outs" su una
    // traccia mono fallisce e su una 4/6/8 canali copre solo 1-2. Si
    // consiglia outch n / inch n, che valgono con qualunque nchnls.
    void warnFixedChannelOpcodes (const juce::String& csdText, int numOutputs, int numInputs);

    // csoundSetMessageCallback (stile printf/va_list) esiste ancora,
    // invariata, in questo branch di Csound 7 (verificato in csound.h):
    // qui dobbiamo formattarlo noi con vsnprintf. csoundSetMessageStringCallback
    // esiste anche in piu' (con un const char* gia' formattato) ma non e'
    // necessaria.
    static void messageCallback (CSOUND* cs, int attr, const char* fmt, va_list args);
    void handleMessage (const juce::String& msg);

    // --- Filtro della consolle (richiesta esplicita: messaggi identici a
    //     raffica, es. "division by zero" a ogni k-cycle, inchiodavano il
    //     plugin). Prima ogni messaggio faceva una callAsync dal thread
    //     audio e un aggiornamento completo della consolle: migliaia al
    //     secondo saturavano il message thread. Ora:
    //   1. handleMessage (thread audio) mette solo in coda (SpinLock, coda
    //      limitata a kMaxPendingMessages - oltre si contano come persi);
    //   2. timerCallback (message thread, ogni kMessageFlushIntervalMs)
    //      svuota la coda e applica il filtro: lo STESSO testo viene
    //      mostrato al massimo kMaxIdenticalMessagesPerWindow volte per
    //      finestra di kRepeatWindowMs; le ripetizioni oltre vengono contate
    //      e riassunte in UNA riga a fine finestra ("repeated N more times").
    //      In piu' al massimo kMaxLinesPerFlush righe per blocco (contro i
    //      flood di messaggi tutti diversi, es. printk);
    //   3. i messaggi filtrati vanno in history e ai listener in UN blocco
    //      (Listener::csoundMessagesReceived).
    void timerCallback() override;
    void flushPendingMessages();

    // Errori con riga (vedi getCodeDiagnostics). Durante compileAndStart i
    // messaggi grezzi (frammenti non spezzati/accorciati) si accumulano in
    // compileOutput, poi parseCompileErrors li legge tutti insieme: Csound
    // stampa "error:", "from file ...", "line N:" in chiamate separate.
    juce::Array<CodeDiagnostic> codeDiagnostics;
    CsoundGraphStore graphStore;
    std::map<int, double> ftableChecksums; // tabella -> checksum dell'ultimo ridisegno

    // Sincronizzazione parametri <-> canali (chnset dal codice Csound), vedi
    // pushChannelParametersToCsound/syncChannel. Indici: float, int, bool,
    // choice in sequenza. syncLastSent/syncHasSent/syncHold: solo thread
    // audio. syncFromCsound: valore normalizzato scritto da Csound in attesa
    // di essere applicato al parametro dal thread dei messaggi (-1 = nessuno).
    static constexpr int numSyncSlots = numChannelParams + numIntParams + numBoolParams + numChoiceParams;
    std::array<cs_float, numSyncSlots> syncLastSent {};
    std::array<bool, numSyncSlots> syncHasSent {};
    std::array<bool, numSyncSlots> syncHold {};
    std::array<std::atomic<float>, numSyncSlots> syncFromCsound;
    // Generazione del motore (incrementata ad ogni nuova istanza pubblicata
    // in activeCsound): il confronto sul PUNTATORE non basta, perche' la
    // nuova istanza viene allocata dopo la distruzione della vecchia e
    // riceve spesso lo stesso indirizzo (BUG: dopo Apply i canali dei
    // parametri non venivano riscritti e restavano a 0 - slider e menu
    // "resettati" finche' non li si toccava).
    std::atomic<std::uint64_t> engineGeneration { 0 };
    std::uint64_t syncEngineGeneration = 0;

    template <typename ToNormalized>
    void syncChannel (CSOUND* cs, int index, const juce::String& name,
                      cs_float hostValue, ToNormalized toNormalized);
    void applyChannelValuesFromCsound();
    juce::String compileOutput;
    bool capturingCompileOutput = false;   // solo message thread
    void finishCompileDiagnostics();
    void scanRuntimeErrors (const juce::StringArray& messages);

    static constexpr int kMessageFlushIntervalMs        = 50;
    static constexpr int kRepeatWindowMs                = 1000;
    static constexpr int kMaxIdenticalMessagesPerWindow = 3;
    static constexpr int kMaxLinesPerFlush              = 20;
    static constexpr int kMaxPendingMessages            = 1024;
    static constexpr int kPendingMessageChars           = 512;
    static constexpr int kMaxRepeatWindows              = 512;

    // Coda dal thread audio: due buffer fissi di messaggi (char[], niente
    // juce::String/allocazioni nel thread audio). Il thread audio scrive in
    // pendingBuffers[pendingWriteIndex]; il flush scambia l'indice sotto
    // lock (O(1)) e legge l'altro buffer fuori dal lock. Messaggi piu' lunghi
    // di kPendingMessageChars vengono troncati.
    struct PendingMessage { char text[kPendingMessageChars]; };
    std::unique_ptr<PendingMessage[]> pendingBuffers[2];
    int pendingCounts[2] { 0, 0 };
    int pendingWriteIndex = 0;
    int droppedMessages = 0;               // coda piena
    void enqueueMessage (const char* text);
    mutable juce::SpinLock pendingMessagesLock; // mutable: letto anche da getCsoundBuildInfo() const

    struct RepeatWindow
    {
        juce::uint32 startMs = 0;
        int shown = 0;
        int suppressed = 0;
    };
    std::map<juce::String, RepeatWindow> repeatWindows; // solo message thread
    static juce::String defaultCsdText();


    // --- Bridge MIDI host <-> Csound (csoundSetHostMIDIIO) ---
    // In: alimentata in processBlock() con i messaggi del blocco corrente,
    // letta da midiInReadCallback durante csoundPerformKsmps() - sempre sul
    // thread audio, quindi nessun lock e' necessario.
    // Out: outgoingMidiBuffer e' valido solo per la durata di processBlock();
    // midiOutWriteCallback ci accoda dentro i messaggi generati da Csound
    // (es. tramite l'opcode midiout).
    static int midiInOpenCallback   (CSOUND* cs, void** userData, const char* devName);
    static int midiInReadCallback   (CSOUND* cs, void* userData, unsigned char* buffer, int nBytes);
    static int midiInCloseCallback  (CSOUND* cs, void* userData);
    static int midiOutOpenCallback  (CSOUND* cs, void** userData, const char* devName);
    static int midiOutWriteCallback (CSOUND* cs, void* userData, const unsigned char* buffer, int nBytes);
    static int midiOutCloseCallback (CSOUND* cs, void* userData);

    // Real-time safety (processBlock): nessuna allocazione nel thread audio.
    // incomingMidiQueue ha capacita' riservata in prepareToPlay (clearQuick la
    // conserva); outgoingMidi e' un membro preallocato (ensureSize) invece di
    // un juce::MidiBuffer locale, che allocava al primo midiout del blocco;
    // engineFinishedPending sostituisce la callAsync dal thread audio a fine
    // performance (letto da timerCallback sul message thread).
    juce::Array<juce::MidiMessage> incomingMidiQueue;
    juce::MidiBuffer outgoingMidi;
    juce::MidiBuffer* outgoingMidiBuffer = nullptr;
    // Posizione nel blocco dell'host dei messaggi MIDI scritti da Csound nel
    // ciclo k in corso: dove comincia l'uscita di quel ciclo (vedi processBlock).
    int midiOutSampleOffset = 0;
    std::atomic<bool> engineFinishedPending { false };

    // Nomi che apeCsound ha mandato a Csound come canali dei parametri da
    // quando il motore e' partito. Mentre si scrive il nome di un parametro
    // nuovo ("ape") ogni lettera e' un nome provvisorio ("a", "ap") e il
    // thread audio crea quel canale in Csound: resterebbe nel motore fino
    // al prossimo Apply e comparirebbe nel Monitor e in Channels. Questi
    // "avanzi di battitura" vanno ignorati: canale toccato da apeCsound,
    // non piu' un parametro, mai nominato nel codice.
    // Righe EVENT dei Toggle: lo strumento apeSlotEvents compilato nel
    // motore in corsa (vedi csoundSlotEventsOrc), ricostruito dal timer
    // poco dopo l'ultima modifica (non a ogni lettera).
    bool slotEventsDirty = false;
    juce::uint32 slotEventsChangedAt = 0;
    int slotEventsGeneration = 0;
    juce::String slotEventsSignature;
    void markSlotEventsDirty();
    void refreshSlotEventsInstrument();

    // Layout dell'editor di QUESTA istanza (finestra, pannelli, gruppi
    // chiusi...): salvato nello stato del plugin (progetto della DAW,
    // standalone all'uscita), MAI nel .csd ne' nel confronto "modificato".
    juce::ValueTree editorViewState;
    mutable juce::CriticalSection editorViewStateLock;
public:
    juce::ValueTree getEditorViewState() const    { const juce::ScopedLock sl (editorViewStateLock); return editorViewState.createCopy(); }
    void setEditorViewState (const juce::ValueTree& v) { const juce::ScopedLock sl (editorViewStateLock); editorViewState = v.createCopy(); }
private:

    juce::StringArray hostTouchedChannels;
    juce::CriticalSection hostTouchedChannelsLock;
    void noteHostChannelName (const juce::String& name);
    bool isTypedChannelLeftover (const juce::String& name, const juce::String& codeText) const;

    // Vedi setAudioPeakWatches: slot contigui (il primo nullptr chiude
    // l'elenco), azzerati quando il motore viene distrutto.
    struct AudioPeakWatch
    {
        std::atomic<cs_float*> ptr { nullptr };
        std::atomic<float> peak { 0.0f };
    };
    std::array<AudioPeakWatch, kMaxAudioPeakWatches> audioPeakWatches;
    void clearAudioPeakWatches() noexcept
    {
        for (auto& w : audioPeakWatches) { w.ptr.store (nullptr); w.peak.store (0.0f); }
    }
    static constexpr int kMidiQueueCapacity = 1024;
    static constexpr int kMidiOutBufferBytes = 16384;

    std::atomic<CSOUND*> activeCsound { nullptr };
    std::atomic<bool> ready { false };
    std::atomic<bool> csoundPaused { false }; // vedi setCsoundPaused
    juce::MidiKeyboardState virtualKeyboardState;   // vedi getVirtualKeyboardState

    // true tra il momento in cui setStateInformation ripristina il testo del
    // .csd e il momento in cui quel testo viene effettivamente compilato -
    // serve perche' l'ordine con cui l'host chiama setStateInformation e
    // prepareToPlay non e' garantito (vedi i due usi in PluginProcessor.cpp).
    std::atomic<bool> pendingStateRestore { false };

    int csKsmps            = 0;
    int csNumChannels      = 0; // canali di output (nchnls) - dimensione di spout
    int csInputChannels    = 0; // canali di input (nchnls_i) - dimensione di spin
    // spin/spout sono nella scala dell'orchestra (0dbfs): l'uscita va divisa
    // per 0dbfs, l'ingresso moltiplicato. Con 0dbfs = 32767 (il default di
    // Csound se il .csd non dichiara 0dbfs = 1) senza questa scala l'audio
    // usciva 32767 volte (90 dB) troppo forte.
    float csOutScale = 1.0f; // 1 / 0dbfs
    float csInScale  = 1.0f; // 0dbfs
    // Posizione corrente (0..csKsmps-1) dentro il tick ksmps: lo stesso indice
    // serve per scrivere l'input host in spin e leggere l'output da spout.
    // Quando arriva a csKsmps, spin e' pieno -> csoundPerformKsmps().
    // Latenza risultante: csKsmps campioni (riportata all'host).
    int ksmpsPos           = 0;

    std::atomic<bool> followCsdChannels { false };

    // Ordine FISICO dei canali della traccia -> indice nel buffer JUCE.
    // JUCE ordina i canali di un layout "con nome" (5.1, 7.1...) nel SUO
    // ordine canonico, che per i surround non coincide con quello in cui
    // la DAW li consegna (VST3: L R C Lfe Ls Rs Sl Sr, in ordine di bit
    // dello speaker arrangement). Senza questa mappa "outch 5" finiva sul
    // canale 7 della traccia (visto in REAPER con una traccia a 8 canali).
    // Per i set discreti/mono/stereo la mappa e' l'identita'.
    std::array<int, kMaxBusChannels> hostOutputIndex {};
    std::array<int, kMaxBusChannels> hostInputIndex {};
    void rebuildHostChannelMaps();
    static void buildPhysicalOrderMap (const juce::AudioChannelSet& set, std::array<int, kMaxBusChannels>& map);
    int compiledHostOutputs = -1; // canali host al momento della compilazione:
    int compiledHostInputs  = -1; // se cambiano, prepareToPlay ricompila
    double compiledSampleRate = 0.0;   // idem per la sample rate (vedi prepareToPlay)
    // --- valori dal vivo (vedi setLiveVariables) ---
    struct LiveRequest { int insno = -1; int count = 0; char vars[kMaxLiveVars][48] {}; };
    juce::SpinLock liveLock;                    // protegge livePending
    LiveRequest livePending, liveCurrent;       // pending: message thread; current: thread audio
    std::atomic<int> liveGeneration { 0 };
    int liveSeenGeneration = -1;                // thread audio
    std::atomic<bool> liveActive { false }, liveFound { false };
    std::array<std::atomic<float>, kMaxLiveVars> liveValues {};
    std::array<std::atomic<char>, kMaxLiveVars> liveRates {};
    std::atomic<int> liveListenIndex { -1 }, liveScopeIndex { -1 };
    std::atomic<int> scoreSectionCount { 0 };   // messaggi "SECTION n:" (vedi processBlock)
    int runawaySectionStrikes = 0;              // thread audio
    void* liveAnchor = nullptr;                 // INSDS* (catena delle istanze attive), thread audio
    const void* liveInstr = nullptr;            // INSTRTXT* dell'ultima ricerca
    std::array<const void*, kMaxLiveVars> liveVarPtrs {};   // CS_VARIABLE* in quell'INSTRTXT
    int liveRetry = 0;
    std::vector<cs_float> liveListenBuffer;     // ksmps campioni della variabile ascoltata
    bool liveListenValid = false;               // thread audio
    std::array<float, kLiveScopeSize> liveScope {};
    std::atomic<int> liveScopeWrite { 0 };
    void liveAfterKsmps (CSOUND* cs) noexcept;  // thread audio, definita in fondo a PluginProcessor.cpp
    bool findLiveAnchor (CSOUND* cs) noexcept;  // thread audio: liveAnchor dalla prima istanza attiva
    static constexpr int kMaxCountedInstr = 512;
    std::atomic<bool> activeNotesWanted { false };
    std::array<std::atomic<int>, kMaxCountedInstr> activeNotes {};
    int activeNotesTick = 0;                    // thread audio
    void countActiveNotes (CSOUND* cs) noexcept;
    void resetLiveCache() noexcept;
    bool standaloneLaunchHandled = false;   // standalone: la prima partenza resta in pausa

    // Sopra questo ksmps, a ogni Apply la console avvisa della latenza sul
    // monitoraggio live (128 campioni = 2.7 ms @ 48 kHz).
    static constexpr int kHighKsmpsWarningThreshold = 128;

    double hostSampleRate = 44100.0;
    int    hostBlockSize  = 512;

    juce::String csdText;
    // Testo del file PRIMA e DOPO il blocco <CsoundSynthesizer> (es. una
    // sezione <Cabbage>), conservato verbatim e riscritto da
    // buildSessionTextFor() - vedi setCsdCodeFromFullText(). Stesso lock
    // di csdText.
    juce::String csdPreamble, csdPostamble;

    // Documento del codice + cronologia di sessione - vedi getCodeDocument().
    // Ordine di dichiarazione voluto: la cronologia (che contiene azioni con
    // riferimenti al documento) viene distrutta PRIMA del documento.
    juce::CodeDocument codeDocument;
    juce::UndoManager sessionUndoManager;
    bool codeUndoGuard = false;
    std::function<void()> codeUndoReveal;
    std::atomic<bool> documentResyncRequested { true }; // prima apertura: sincronizza
    juce::String restoredSessionHash;                    // vedi getRestoredSessionHash() - sotto sessionLock

    // Vedi setEditorDraft()/getEditorDraft(). hasEditorDraft distingue "nessuna
    // bozza" da "bozza vuota" (l'utente ha cancellato tutto). Stesso lock di
    // csdText.
    juce::String editorDraft;
    bool hasEditorDraft = false;
    mutable juce::CriticalSection csdTextLock;

    // Sessione collegata a un file - vedi getLinkedCsdFile() e il commento
    // su getStateInformation(). Tutti protetti da sessionLock perche'
    // setStateInformation puo' arrivare da un thread qualsiasi dell'host
    // mentre l'editor legge dal message thread.
    juce::File linkedCsdFile;
    juce::File bookmarkedFile;                // file a cui si riferisce fileBookmark (iOS)
    juce::URL  chooserUrl;                    // URL del picker per bookmarkedFile (iOS), se disponibile in questa sessione
    mutable juce::MemoryBlock fileBookmark;   // mutable: accessFile() const lo rinnova se stale
    juce::Time linkedFileModTimeAtLoad;       // vedi hasLinkedFileChangedOnDisk()
    juce::String sessionBaselineHash;         // vedi getSessionBaselineHash()
    bool linkedFileMissing = false;           // vedi isLinkedFileMissing()
    bool restoredDirty = false;               // vedi wasRestoredDirty()

    // Le lambda passate a juce::MessageManager::callAsync catturano `this`:
    // se l'host distrugge il processor prima che il messaggio venga eseguito,
    // accederebbero a un oggetto distrutto. Ogni lambda cattura anche una
    // COPIA di questo flag e non fa nulla se e' diventato false - il
    // distruttore lo azzera per primo (stesso thread dei messaggi su cui
    // girano le lambda, quindi nessuna corsa). Un flag condiviso invece di
    // juce::WeakReference per non dipendere da come la classe base
    // juce::AudioProcessor dichiara (o no) la propria master reference.
    std::shared_ptr<std::atomic<bool>> aliveFlag = std::make_shared<std::atomic<bool>> (true);
    mutable juce::CriticalSection sessionLock;

    // Ricalcola sessionBaselineHash dallo stato ATTUALE (da chiamare dopo
    // ogni load/ripristino riuscito, FUORI da sessionLock: buildSessionText
    // prende i lock degli slot).
    void updateSessionBaselineHash();

    // Buffer circolare dei messaggi della console: riempito in handleMessage
    // a prescindere dal fatto che un editor sia aperto o no, cosi' quando la
    // UI viene (ri)aperta puo' recuperare la storia recente invece di
    // trovare la console vuota anche se Csound e' in esecuzione da tempo.
    static constexpr int messageHistoryCapacity = 500;

    // Banner di avvio di Csound (vedi getCsoundBuildInfo), scritto dal
    // thread audio in handleMessage sotto pendingMessagesLock.
    juce::String csoundBannerLine, csoundCommitLine;
    juce::StringArray messageHistory;
    mutable juce::CriticalSection messageHistoryLock;

    juce::ListenerList<Listener> listeners;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (CsoundAudioProcessor)
};
