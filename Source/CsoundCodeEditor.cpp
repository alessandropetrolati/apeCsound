#include "CsoundCodeEditor.h"
#include "CsoundSyntaxHelpers.h"
#include "CsoundNavigation.h"
#include "CsoundActionSheet.h"
#include "CsoundShortcuts.h"
#include "CsoundTokeniser.h"
#include "IOSKeyboard.h"
#include "CsoundEditCallout.h" // [EDIT-CALLOUT]
#include <cmath>
#include <limits>

CsoundCodeEditor::CsoundCodeEditor (juce::CodeDocument& doc, juce::CodeTokeniser* tok)
    : CodeView (doc, tok),
      codeDocument (doc)
{
    csoundTokeniser = dynamic_cast<CsoundTokeniser*> (tok);
    udoHighlightTimer.startTimer (50);   // documento gia' pieno (editor riaperto)
    setTabSize (indentSpaces, true); // Tab = 4 spazi, mai caratteri tab reali.
    codeDocument.addListener (this);

    jumpBackButton.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff4aa3b8).withAlpha (0.92f));
    jumpBackButton.setColour (juce::TextButton::textColourOffId, juce::Colour (0xff0b1116));
    jumpBackButton.getProperties().set ("circular", true);
    jumpBackButton.setMouseCursor (juce::MouseCursor::PointingHandCursor);
    jumpBackButton.setWantsKeyboardFocus (false);
    jumpBackButton.onClick = [this] { jumpBack(); grabKeyboardFocus(); };
    addChildComponent (jumpBackButton);

    // Autocompletamento disponibile da subito, prima ancora che il motore
    // Csound sia mai partito: seed con la tabella del manuale, che poi
    // setOpcodeSignatures() amplia con l'elenco reale del motore.
    for (auto& entry : CsoundOpcodeHelpData::table)
        allOpcodeNames.addIfNotAlreadyThere (juce::String (entry.name));
    allOpcodeNames.sort (true);

    // Il popup di autocompletamento vive come figlio dell'editor stesso:
    // intercetta il mouse (per hover/click, vedi i due lambda sotto) ma
    // non diventa MAI focalizzabile da tastiera - altrimenti si rischia
    // di riaprire la stessa classe di problemi di focus vista con la DAW.
    addChildComponent (suggestionPopup);
    suggestionPopup.setVisible (false);

    // Hover -> aggiorna la selezione (sincronizzata con quella da tastiera);
    // click -> accetta il suggerimento sotto il mouse. Nessuno dei due
    // richiede il focus da tastiera (SuggestionPopup non lo richiede mai),
    // quindi non interferiscono con la questione del focus-stealing.
    suggestionPopup.onHoverIndex = [this] (int index)
    {
        if (index >= 0 && index < currentSuggestions.size())
        {
            suggestionPopup.selectedIndex = index;
            suggestionPopup.repaint();
            pushSignatureHelpForSelectedSuggestion();
        }
    };

    suggestionPopup.onClickIndex = [this] (int index)
    {
        if (index >= 0 && index < currentSuggestions.size())
        {
            acceptSuggestion (currentSuggestions.getReference (index));
            grabKeyboardFocus(); // il click e' andato al popup, non all'editor
        }
    };

    // [EDIT-CALLOUT] bolla di editing touch (vedi CsoundEditCallout.h)
    addChildComponent (editCallout);
    editCallout.onItemSelected = [this] (int id) { performContextMenuItem (id); };
}

CsoundCodeEditor::~CsoundCodeEditor()
{
    codeDocument.removeListener (this);
}

//==============================================================================
juce::String CsoundCodeEditor::stripCommentAndTrim (const juce::String& lineText)
{
    auto s = lineText;

    const auto semicolon = s.indexOfChar (';');
    if (semicolon >= 0)
        s = s.substring (0, semicolon);

    const auto slashSlash = s.indexOf ("//");
    if (slashSlash >= 0)
        s = s.substring (0, slashSlash);

    return s.trim();
}

bool CsoundCodeEditor::startsWithDedentKeyword (const juce::String& trimmedLine)
{
    if (trimmedLine.isEmpty())
        return false;

    static const juce::StringArray dedentStarters { "endin", "endif", "od", "endop" };

    const auto firstWord = trimmedLine.upToFirstOccurrenceOf (" ", false, false)
                                       .upToFirstOccurrenceOf ("\t", false, false)
                                       .toLowerCase();

    if (dedentStarters.contains (firstWord))
        return true;

    // "else"/"elseif" chiudono il ramo if/elseif precedente prima di
    // eventualmente aprirne uno nuovo (vedi opensBlock).
    return firstWord == "else" || firstWord == "elseif";
}

bool CsoundCodeEditor::opensBlock (const juce::String& trimmedLine)
{
    if (trimmedLine.isEmpty())
        return false;

    const auto lower = trimmedLine.toLowerCase();
    const auto firstWord = lower.upToFirstOccurrenceOf (" ", false, false)
                                 .upToFirstOccurrenceOf ("\t", false, false);

    if (firstWord == "instr" || firstWord == "opcode")
        return true;

    // if ... then / elseif ... then
    if (lower.endsWith (" then") || lower == "then")
        return true;

    // while ... do / until ... do
    if (lower.endsWith (" do") || lower == "do")
        return true;

    if (firstWord == "else")
        return true;

    return false;
}

int CsoundCodeEditor::indentDepthBeforeLine (int lineIndex) const
{
    auto& doc = getDocument();
    int depth = 0;

    for (int i = 0; i < lineIndex; ++i)
    {
        const auto trimmed = stripCommentAndTrim (doc.getLine (i));

        if (trimmed.isEmpty())
            continue;

        // instr / opcode / endin / endop stanno sempre a colonna 0: un
        // if senza endif dentro uno strumento non sposta quelli dopo
        const auto w = trimmed.upToFirstOccurrenceOf (" ", false, false).upToFirstOccurrenceOf ("\t", false, false).toLowerCase();
        if (w == "endin" || w == "endop") { depth = 0; continue; }
        if (w == "instr" || w == "opcode") { depth = 1; continue; }

        if (startsWithDedentKeyword (trimmed))
            depth = juce::jmax (0, depth - 1);

        if (opensBlock (trimmed))
            ++depth;
    }

    return depth;
}

//==============================================================================
void CsoundCodeEditor::handleReturnKey()
{
    auto& doc = getDocument();
    int line = getCaretPos().getLineNumber();

    // Return su una riga che chiude un blocco (endin, endop, endif, od,
    // else...): prima la si riallinea al suo blocco (endin sotto instr),
    // anche se la parola e' arrivata dall'autocompletamento o da un incolla.
    // endin / endop esclusi: restano dove l'utente li ha messi.
    {
        const auto t = stripCommentAndTrim (doc.getLine (line));
        const auto w = t.upToFirstOccurrenceOf (" ", false, false).upToFirstOccurrenceOf ("\t", false, false).toLowerCase();

        if (! isReadOnly() && startsWithDedentKeyword (t) && w != "endin" && w != "endop")
            reindentLine (line);
    }

    const auto caret = getCaretPos();
    line = caret.getLineNumber();

    const auto textUpToCaret   = doc.getLine (line).substring (0, caret.getIndexInLine());
    const auto trimmedCurrent  = stripCommentAndTrim (textUpToCaret);

    int depth = indentDepthBeforeLine (line);

    if (startsWithDedentKeyword (trimmedCurrent))
        depth = juce::jmax (0, depth - 1);

    if (opensBlock (trimmedCurrent))
        ++depth;

    {
        const auto w = trimmedCurrent.upToFirstOccurrenceOf (" ", false, false).upToFirstOccurrenceOf ("\t", false, false).toLowerCase();
        if (w == "endin" || w == "endop") depth = 0;          // dopo un blocco chiuso: colonna 0
        if (w == "instr" || w == "opcode") depth = 1;         // dentro uno strumento appena aperto
    }

    const auto newIndent = juce::String::repeatedString (" ", indentSpaces * depth);

    CodeView::insertTextAtCaret ("\n" + newIndent);
}

bool CsoundCodeEditor::keyPressed (const juce::KeyPress& key)
{
    // Scorciatoie come Xcode: Cmd+/ commenta/decommenta le righe selezionate,
    // Ctrl+I re-indenta (Cmd+] / Cmd+[ indent/unindent sono in CodeView).
    if (key == juce::KeyPress::escapeKey && jumpBackButton.isVisible()) { dismissJumpBackButton(); return true; }
    if (CsoundShortcuts::isJumpToDefinition (key)) { jumpToDefinitionAt (getCaretPos()); return true; }
    if (CsoundShortcuts::isJumpBack (key) && jumpBack()) return true;   // cronologia vuota: il tasto fa il suo solito lavoro

    if (! isReadOnly())
    {
        if (CsoundShortcuts::isToggleComment (key)) { toggleCommentOnSelectedLines(); return true; }
        if (key == CsoundShortcuts::reindent())     { indentSelectedLines(); return true; }
    }

    // Cmd+Z / Cmd+Shift+Z: intercettati QUI, PRIMA di passare alla classe
    // base, perche' CodeEditorComponent::keyPressed (tramite
    // TextEditorKeyMapper::invokeKeyFunction) li consumerebbe da solo per
    // il proprio undo/redo testuale interno (document.getUndoManager()),
    // bypassando completamente la cronologia unica condivisa con il
    // pannello Parametri (vedi sharedUndoManager/performUndo()/
    // performRedo() in PluginEditor). Instradandoli qui verso
    // onUndoRequested/onRedoRequested, editor di codice e pannello
    // Parametri restano sempre sincronizzati con Cmd+Z tanto quanto con il
    // menu hamburger.
    // 'Z' MAIUSCOLA, non 'z': per convenzione JUCE, KeyPress::keyCode per i
    // tasti-lettera e' SEMPRE il codice ASCII maiuscolo, indipendentemente
    // da Shift (che e' nei modifiers, non nel keyCode) - BUG corretto qui
    // (era 'z' minuscola, che non corrisponde MAI a un vero evento Cmd+Z/
    // Cmd+Shift+Z): per questo lo shortcut da tastiera non funzionava piu'
    // una volta che l'editor ha iniziato a intercettarlo qui PRIMA della
    // classe base invece di lasciarlo passare al suo undo testuale interno
    // (che usa internamente i codici giusti, da cui "prima funzionava").
    if (key == juce::KeyPress ('Z', juce::ModifierKeys::commandModifier, 0))
    {
        if (onUndoRequested)
        {
            onUndoRequested();
            return true;
        }
    }

    // Shift+Return: Evaluate (come SuperCollider; Cmd+Return e' Apply) -
    // vedi evaluateSelectionOrBlock(). Intercettato qui, prima che Return
    // inserisca un a capo.
    if (key == CsoundShortcuts::evaluate())
    {
        evaluateSelectionOrBlock();
        return true;
    }

    // Cmd+Shift+Z e ANCHE Cmd+Y: TextEditorKeyMapper (usato da
    // CodeEditorComponent::keyPressed) accetta entrambi per il redo. Se
    // Cmd+Y arrivasse alla classe base farebbe redo SOLO sul document,
    // disallineando le due cronologie (vedi CodeEditTransactionProxy).
    if (key == juce::KeyPress ('Z', juce::ModifierKeys::commandModifier | juce::ModifierKeys::shiftModifier, 0)
        || key == juce::KeyPress ('Y', juce::ModifierKeys::commandModifier, 0))
    {
        if (onRedoRequested)
        {
            onRedoRequested();
            return true;
        }
    }

    // Esc e' un interruttore per il popup dei suggerimenti: se e' chiuso,
    // la prima pressione lo apre (invocazione manuale dell'autocompletamento
    // sulla parola al caret, anche se non e' ancora stata digitata una
    // nuova lettera); se e' gia' aperto, la pressione successiva lo
    // richiude. Se non c'e' nulla da aprire (nessuna parola al caret),
    // lasciamo che Esc continui a fare quel che farebbe normalmente (es.
    // l'host potrebbe usarlo per altro).
    if (key == juce::KeyPress::escapeKey)
    {
        if (suggestionPopup.isVisible())
        {
            hideSuggestions();
            return true;
        }

        if (onEscapeKey != nullptr && onEscapeKey())
            return true;

        return forceShowSuggestions();
    }

    // Mentre il popup di autocompletamento e' visibile, le freccie Su/Giu
    // spostano la selezione (invece di spostare il caret nel documento),
    // Invio e Tab accettano il suggerimento evidenziato. Qualunque altro
    // tasto passa al comportamento normale (e quindi, piu' sotto,
    // ricalcola l'help/i suggerimenti in base alla nuova posizione del
    // caret o al nuovo testo digitato).
    if (! currentSuggestions.isEmpty())
    {
        if (key == juce::KeyPress::downKey)
        {
            moveSuggestionSelection (1);
            return true;
        }

        if (key == juce::KeyPress::upKey)
        {
            moveSuggestionSelection (-1);
            return true;
        }

        if (key == juce::KeyPress::returnKey || key == juce::KeyPress::tabKey)
        {
            acceptSuggestion (currentSuggestions.getReference (suggestionPopup.selectedIndex));
            return true;
        }
    }

    // Modalita' parametri (vedi enterParameterMode): Tab/Shift+Tab
    // navigano i token della riga inserita; Esc, Invio e freccie escono.
    if (parameterMode)
    {
        if (key.isKeyCode (juce::KeyPress::tabKey))
        {
            if (! selectParameterToken (! key.getModifiers().isShiftDown()))
                exitParameterMode();

            return true;
        }

        if (key == juce::KeyPress::escapeKey)
        {
            exitParameterMode();
            return true;
        }

        if (key == juce::KeyPress::returnKey || key.isKeyCode (juce::KeyPress::upKey) || key.isKeyCode (juce::KeyPress::downKey)
            || key.isKeyCode (juce::KeyPress::leftKey) || key.isKeyCode (juce::KeyPress::rightKey)
            || key.isKeyCode (juce::KeyPress::homeKey) || key.isKeyCode (juce::KeyPress::endKey))
            exitParameterMode();
    }

    const bool handled = CodeView::keyPressed (key);

    // Qualunque altro tasto (freccie, Home/End, Page Up/Down...) puo' aver
    // spostato il caret senza passare da codeDocumentTextInserted/Deleted:
    // ricalcoliamo l'help cosi' "portare la selezione sull'opcode" con la
    // tastiera funziona esattamente come cliccarci sopra o digitarlo.
    updateOpcodeHelp();

    return handled;
}

void CsoundCodeEditor::showContextMenu (juce::Point<int> localPos)
{
    const auto contextMenuPos = getPositionAt (localPos.x, localPos.y);
    contextMenuIndex = contextMenuPos.getPosition();
    int tl = 0, tc = 0, tlen = 0;
    const bool hasDefinition = definitionAt (contextMenuPos, tl, tc, tlen);

    const bool hasSelection = getHighlightedRegion().getLength() > 0;
    const bool canPaste = IOSKeyboard::clipboardHasText(); // non legge gli appunti (avviso iOS 16+)

    std::vector<CsoundActionSheetItem> items;

    auto add = [&items] (int id, const juce::String& text, CsoundActionSheetIcon icon, bool enabled = true)
    {
        namespace SC = CsoundShortcuts;
        CsoundActionSheetItem item;
        item.id = id; item.text = text; item.icon = icon; item.enabled = enabled;

        switch (id)
        {
            case ctxCut:       item.shortcut = SC::label (SC::cmd ('X')); break;
            case ctxCopy:      item.shortcut = SC::label (SC::cmd ('C')); break;
            case ctxPaste:     item.shortcut = SC::label (SC::cmd ('V')); break;
            case ctxSelectAll: item.shortcut = SC::label (SC::cmd ('A')); break;
            case ctxUndo:      item.shortcut = SC::label (SC::undo()); break;
            case ctxRedo:      item.shortcut = SC::label (SC::redo()); break;
            case ctxIndent:    item.shortcut = SC::label (SC::reindent()); break;
            case ctxComment:   item.shortcut = SC::label (SC::toggleComment()); break;
            case ctxEvaluate:  item.shortcut = SC::label (SC::evaluate()); break;
            case ctxJumpToDefinition: item.shortcut = SC::label (SC::jumpToDefinition()); break;
            case ctxJumpBack:  item.shortcut = SC::label (SC::jumpBack()); break;
            default: break;
        }

        items.push_back (item);
    };

    contextMenuOpcode = manualOpcodeAt (contextMenuPos);

    if (hasDefinition || canJumpBack())
    {
        add (ctxJumpToDefinition, "Jump to Definition", CsoundActionSheetIcon::codeBraces, hasDefinition);
        add (ctxJumpBack,         "Go Back",            CsoundActionSheetIcon::undo,       canJumpBack());
        items.push_back (CsoundActionSheetItem::separator());
    }
    if (contextMenuOpcode.isNotEmpty() && onOpenOpcodeManualRequested != nullptr)
    {
        add (ctxOpcodeManual, "Open \"" + contextMenuOpcode + "\" in Csound Manual", CsoundActionSheetIcon::book);
        items.push_back (CsoundActionSheetItem::separator());
    }
    add (ctxCut,       "Cut",        CsoundActionSheetIcon::cut,       hasSelection);
    add (ctxCopy,      "Copy",       CsoundActionSheetIcon::copy,      hasSelection);
    add (ctxPaste,     "Paste",      CsoundActionSheetIcon::paste,     canPaste);
    add (ctxDelete,    "Delete",     CsoundActionSheetIcon::trash,     hasSelection);
    add (ctxSelectAll, "Select All", CsoundActionSheetIcon::selectAll);
    items.push_back (CsoundActionSheetItem::separator());
    add (ctxUndo, "Undo", CsoundActionSheetIcon::undo, onUndoRequested != nullptr || getDocument().getUndoManager().canUndo());
    add (ctxRedo, "Redo", CsoundActionSheetIcon::redo, onRedoRequested != nullptr || getDocument().getUndoManager().canRedo());
    items.push_back (CsoundActionSheetItem::separator());
    add (ctxIndent,  "Indent", CsoundActionSheetIcon::indent);
    add (ctxComment, areSelectedLinesCommented() ? "Uncomment" : "Comment", CsoundActionSheetIcon::comment);
    items.push_back (CsoundActionSheetItem::separator());
    add (ctxEvaluate, hasSelection ? "Evaluate Selection" : "Evaluate Block / Line", CsoundActionSheetIcon::codeBraces, onEvaluateRequested != nullptr);

    juce::Component::SafePointer<CsoundCodeEditor> safeThis (this);

    // show() risale da qui all'AudioProcessorEditor (vedi CsoundActionSheet::show).
    CsoundActionSheet::show (*this, "", std::move (items), [safeThis] (int result)
    {
        if (safeThis != nullptr)
            safeThis->performContextMenuItem (result);
    });
}

juce::String CsoundCodeEditor::manualOpcodeAt (const juce::CodeDocument::Position& pos)
{
    const auto line = codeDocument.getLine (pos.getLineNumber());
    const int col = juce::jlimit (0, line.length(), pos.getIndexInLine());
    auto isWordChar = [] (juce::juce_wchar c) { return juce::CharacterFunctions::isLetterOrDigit (c) || c == '_'; };

    int s = col, e = col;
    while (s > 0 && isWordChar (line[s - 1])) --s;
    while (e < line.length() && isWordChar (line[e])) ++e;
    if (e <= s)
        return {};

    // Dentro un commento ";" o "//" non e' un opcode.
    {
        const auto before = line.substring (0, s);
        if (before.containsChar (';') || before.contains ("//"))
            return {};
    }

    const auto word = line.substring (s, e);
    if (juce::CharacterFunctions::isDigit (word[0]))
        return {};

    rescanUserOpcodesIfNeeded();
    if (findUserOpcode (word) != nullptr)
        return {};   // UDO del file: niente pagina nel manuale

    return allOpcodeNames.contains (word) ? word : juce::String();
}

void CsoundCodeEditor::performContextMenuItem (int result)
{
    switch (result)
    {
        case ctxCut:       cutToClipboard(); break;
        case ctxCopy:      copyToClipboard(); break;
        case ctxPaste:     pasteFromClipboard(); break;
        case ctxDelete:    deleteSelection(); break;
        case ctxSelectAll: selectAll(); break;
        case ctxUndo:      if (onUndoRequested) onUndoRequested(); else undo(); break;
        case ctxRedo:      if (onRedoRequested) onRedoRequested(); else redo(); break;
        case ctxIndent:    indentSelectedLines(); break;
        case ctxComment:   toggleCommentOnSelectedLines(); break;
        case ctxEvaluate:  evaluateSelectionOrBlock(); break;
        case ctxJumpToDefinition: jumpToDefinitionAt (juce::CodeDocument::Position (codeDocument, contextMenuIndex)); break;
        case ctxJumpBack:  jumpBack(); break;
        case ctxOpcodeManual: if (onOpenOpcodeManualRequested && contextMenuOpcode.isNotEmpty()) onOpenOpcodeManualRequested (contextMenuOpcode); break;
        default: break;
    }

   #if ! JUCE_IOS
    grabKeyboardFocus(); // su iOS farebbe comparire la tastiera a schermo dopo ogni voce
   #endif
}

// [EDIT-CALLOUT] ---------------------------------------------------------------
void CsoundCodeEditor::showTouchEditMenu (juce::Rectangle<int> selectionArea)
{
    const bool hasSelection = getHighlightedRegion().getLength() > 0;
    const bool canPaste = IOSKeyboard::clipboardHasText();

    std::vector<CsoundEditCallout::Item> items;
    auto add = [&items] (int id, const juce::String& text, CsoundActionSheetIcon icon, bool enabled = true)
    {
        items.push_back ({ id, text, enabled, icon });
    };

    // Jump to Definition sul nome selezionato (iOS: nessun Cmd+clic).
    contextMenuIndex = getSelectionStart().getPosition();
    {
        int tl = 0, tc = 0, tlen = 0;
        if (definitionAt (getSelectionStart(), tl, tc, tlen))
            add (ctxJumpToDefinition, "Definition", CsoundActionSheetIcon::codeBraces);
        if (canJumpBack())
            add (ctxJumpBack, "Back", CsoundActionSheetIcon::undo);
        contextMenuOpcode = manualOpcodeAt (getSelectionStart());
        if (contextMenuOpcode.isNotEmpty() && onOpenOpcodeManualRequested != nullptr)
            add (ctxOpcodeManual, "Manual", CsoundActionSheetIcon::book);
    }

    add (ctxCut,       "Cut",        CsoundActionSheetIcon::cut,       hasSelection);
    add (ctxCopy,      "Copy",       CsoundActionSheetIcon::copy,      hasSelection);
    add (ctxPaste,     "Paste",      CsoundActionSheetIcon::paste,     canPaste);
    add (ctxSelectAll, "Select All", CsoundActionSheetIcon::selectAll);
    add (ctxUndo,      "Undo",       CsoundActionSheetIcon::undo, onUndoRequested != nullptr || getDocument().getUndoManager().canUndo());
    add (ctxRedo,      "Redo",       CsoundActionSheetIcon::redo, onRedoRequested != nullptr || getDocument().getUndoManager().canRedo());
    add (ctxIndent,    "Indent",     CsoundActionSheetIcon::indent);
    add (ctxComment,   areSelectedLinesCommented() ? "Uncomment" : "Comment", CsoundActionSheetIcon::comment);
    add (ctxEvaluate,  "Evaluate",   CsoundActionSheetIcon::codeBraces, onEvaluateRequested != nullptr);

    editCallout.show (selectionArea, std::move (items));
}

void CsoundCodeEditor::hideTouchEditMenu()
{
    editCallout.hide();
}
// ------------------------------------------------------------------------------

void CsoundCodeEditor::focusLost (juce::Component::FocusChangeType cause)
{
    CodeView::focusLost (cause);

    // Un click fuori dall'editor (o fuori dalla finestra del plugin) fa
    // perdere il focus da tastiera: e' il segnale piu' affidabile per
    // "l'utente e' andato altrove", quindi chiudiamo il popup di
    // autocompletamento. La barra di help fissa invece resta com'e': non
    // e' un popup "flottante" che infastidisce, puo' restare a mostrare
    // l'ultimo opcode selezionato.
    hideSuggestions();
}

void CsoundCodeEditor::caretPositionMoved()
{
    if (onViewMoved) onViewMoved();
    // Click, tap, trascinamento o freccie: l'help della barra segue il
    // caret (prima era fatto in mouseDown/mouseUp, ora e' CodeView a
    // gestire mouse e touch e a notificare qui).
    updateOpcodeHelp();

    if (onCaretChannelChanged)
        onCaretChannelChanged (channelNameAtCaret());
}

void CsoundCodeEditor::evaluateSelectionOrBlock()
{
    auto& doc = getDocument();
    int startLine, endLine;
    juce::String text;

    const auto selStart = getSelectionStart();
    const auto selEnd   = getSelectionEnd();

    if (selStart.getPosition() != selEnd.getPosition())
    {
        text = doc.getTextBetween (selStart, selEnd);
        startLine = selStart.getLineNumber();
        endLine   = selEnd.getLineNumber();
        if (selEnd.getIndexInLine() == 0 && endLine > startLine)
            --endLine; // selezione che finisce a inizio riga: quella riga non e' inclusa
    }
    else
    {
        // Blocco instr/opcode che contiene il caret, altrimenti la riga.
        const int caretLine = getCaretPos().getLineNumber();
        const int numLines = doc.getNumLines();

        auto firstWord = [&doc] (int line)
        {
            const auto t = doc.getLine (line).trim();
            return t.upToFirstOccurrenceOf (" ", false, false).upToFirstOccurrenceOf ("\t", false, false);
        };

        startLine = endLine = caretLine;
        int blockStart = -1;
        for (int l = caretLine; l >= 0; --l)
        {
            const auto w = firstWord (l);
            if (w == "endin" || w == "endop") { if (l != caretLine) break; }
            if (w == "instr" || w == "opcode") { blockStart = l; break; }
        }

        if (blockStart >= 0)
        {
            for (int l = blockStart + 1; l < numLines; ++l)
            {
                const auto w = firstWord (l);
                if (w == "endin" || w == "endop")
                {
                    if (l >= caretLine) { startLine = blockStart; endLine = l; }
                    break;
                }
                if (w == "instr" || w == "opcode")
                    break; // blocco non chiuso: resta la riga
            }
        }

        text = doc.getTextBetween (juce::CodeDocument::Position (doc, startLine, 0),
                                   juce::CodeDocument::Position (doc, endLine, doc.getLine (endLine).length()));
    }

    if (text.trim().isEmpty())
        return;

    evalFlashLines = { startLine, endLine };
    evalFlash = 1.0f;
    evalFlashTimer.onTick = [this]
    {
        evalFlash -= 1.0f / 18.0f; // ~0.6 s a 30 Hz
        if (evalFlash <= 0.0f) { evalFlash = 0.0f; evalFlashTimer.stopTimer(); }
        repaint();
    };
    evalFlashTimer.startTimerHz (30);
    repaint();

    if (onEvaluateRequested)
        onEvaluateRequested (text);
}

juce::String CsoundCodeEditor::channelNameAtCaret() const
{
    const auto caret = getCaretPos();
    return csoundSyntax::channelNameInLine (caret.getLineText(), caret.getIndexInLine());   // vedi CsoundSyntaxHelpers.h
}

//==============================================================================
// Drag and drop di uno slot dal pannello parametri (CsoundParameterMappingPanel::
// ParamRow/IntParamRow/BoolParamRow/ChoiceParamRow/GenericParamRow, vedi
// PluginEditor::parameterPanel) - vedi il commento in testa alla classe in
// CsoundCodeEditor.h. Il "description" del drag e' una juce::var stringa nel
// formato "csoundChannel:<nome canale>\x01<commento di configurazione>",
// creata dal mouseDrag di quelle classi - il separatore e' il carattere di
// controllo 0x01 (SOH), che non puo' comparire ne' in un nome canale digitato
// dall'utente ne' nel commento stesso (tutti e due testo semplice), cosi'
// channelDragSeparatorChar non e' mai ambiguo con il resto del contenuto. Il
// commento (puo' essere vuoto, es. canale non ancora assegnato) e' gia'
// completamente formattato ("SLIDER FLOAT: Min=0; Max=10; ...", vedi
// makeFloatConfigComment() ecc. in CsoundParameterEditor.cpp) - qui serve
// solo anteporgli ";" e metterlo su una riga propria PRIMA del chnget
// (commento Csound classico, non "/* */" - vedi itemDropped sotto).
namespace
{
    const juce::String channelDragPrefix = "csoundChannel:";
    constexpr juce_wchar channelDragSeparatorChar = 0x01;
}

bool CsoundCodeEditor::isInterestedInDragSource (const SourceDetails& dragSourceDetails)
{
    return dragSourceDetails.description.toString().startsWith (channelDragPrefix);
}

void CsoundCodeEditor::itemDragEnter (const SourceDetails& dragSourceDetails)
{
    itemDragMove (dragSourceDetails);
}

void CsoundCodeEditor::itemDragMove (const SourceDetails& dragSourceDetails)
{
    const auto newLine = getPositionAt (dragSourceDetails.localPosition.x, dragSourceDetails.localPosition.y).getLineNumber();

    if (newLine != dragHighlightLine)
    {
        dragHighlightLine = newLine;
        repaint();
    }
}

void CsoundCodeEditor::itemDragExit (const SourceDetails&)
{
    dragHighlightLine = -1;
    repaint();
}

void CsoundCodeEditor::itemDropped (const SourceDetails& dragSourceDetails)
{
    dragHighlightLine = -1;
    repaint();

    const auto afterPrefix = dragSourceDetails.description.toString().fromFirstOccurrenceOf (channelDragPrefix, false, false);
    const auto channelName = afterPrefix.upToFirstOccurrenceOf (juce::String::charToString (channelDragSeparatorChar), false, false);
    const auto configComment = afterPrefix.fromFirstOccurrenceOf (juce::String::charToString (channelDragSeparatorChar), false, false);

    if (channelName.isEmpty())
        return;

    // Riga puntata dal mouse al rilascio - il chnget viene inserito come
    // riga propria PRIMA di quella, non in mezzo al testo esistente a
    // quella colonna (vedi commento in CsoundCodeEditor.h).
    const auto dropPosition = getPositionAt (dragSourceDetails.localPosition.x, dragSourceDetails.localPosition.y);
    const int dropLine = dropPosition.getLineNumber();
    const juce::CodeDocument::Position lineStart (codeDocument, dropLine, 0);

    // Nome variabile derivato dal nome canale: prefisso "k" (control-rate -
    // il caso piu' comune per un parametro automatizzato) + nome canale
    // senza spazi, cosi' "Nakisano Poms" diventa "kNakisanoPoms".
    const auto varName = "k" + channelName.removeCharacters (" \t");

    // Stessa indentazione che avrebbe una riga nuova inserita li' (vedi
    // indentDepthBeforeLine, usata anche da handleReturnKey/reindentLine per
    // lo stesso scopo): cosi' un chnget trascinato dentro un instr risulta
    // gia' indentato correttamente, non sempre a colonna 0.
    const auto indent = juce::String::repeatedString (" ", indentSpaces * indentDepthBeforeLine (dropLine));

    // Commento di configurazione (richiesta esplicita): un commento Csound
    // CLASSICO (";...", non "/* */") su una riga PROPRIA, PRIMA del chnget
    // (stessa indentazione) - non accodato in coda alla stessa riga. Vuoto
    // (nessuna riga di commento) se configComment non conteneva nulla
    // (dovrebbe sempre contenerlo, essendo lo slot gia' assegnato -
    // channelName non sarebbe vuoto altrimenti).
    const auto commentLine = configComment.isNotEmpty() ? (indent + ";" + configComment + "\n") : juce::String();
    const auto lineText = commentLine + indent + varName + " chnget \"" + channelName + "\"\n";

    moveCaretTo (lineStart, false);
    insertTextAtCaret (lineText);
    grabKeyboardFocus();
}

void CsoundCodeEditor::paintOverChildren (juce::Graphics& g)
{
    // Jump to Definition: nome sotto il mouse con Cmd premuto, sottolineato
    // nel colore del caret (come un link).
    if (! definitionLink.isEmpty())
    {
        const juce::CodeDocument::Position a (codeDocument, definitionLink.getStart());
        const juce::CodeDocument::Position b (codeDocument, definitionLink.getEnd());
        const auto ra = getCharacterBounds (a), rb = getCharacterBounds (b);
        if (a.getLineNumber() == b.getLineNumber())
        {
            g.setColour (findColour (CodeView::caretColourId).withAlpha (0.9f));
            g.fillRect ((float) ra.getX(), (float) ra.getBottom() - 2.0f, (float) (rb.getX() - ra.getX()), 1.5f);
        }
    }

    // Lampo "Evaluate" sulle righe appena inviate al motore.
    if (evalFlash > 0.0f)
    {
        const int firstLine = getFirstLineOnScreen();
        const int lastLine  = firstLine + getNumLinesOnScreen() + 1;
        const int a = juce::jmax (evalFlashLines.getStart(), firstLine);
        const int b = juce::jmin (evalFlashLines.getEnd(), lastLine);
        if (a <= b)
        {
            const auto top    = getCharacterBounds (juce::CodeDocument::Position (codeDocument, a, 0));
            const auto bottom = getCharacterBounds (juce::CodeDocument::Position (codeDocument, b, 0));
            juce::Rectangle<float> r (0.0f, (float) top.getY(), (float) getWidth(), (float) (bottom.getBottom() - top.getY()));
            g.setColour (juce::Colour (0xff2ec4b6).withAlpha (0.28f * evalFlash));
            g.fillRect (r);
        }
    }

    // Occorrenze della ricerca (vedi setSearchQuery): solo quelle sulle
    // righe visibili. Riempimento SEMI-trasparente, cosi' il testo sotto
    // resta leggibile; la corrente e' piu' marcata e ha un bordo.
    if (! searchMatches.empty())
    {
        const int firstLine = getFirstLineOnScreen();
        const int lastLine  = firstLine + getNumLinesOnScreen() + 1;
        const float lineHeight = (float) getLineHeight();

        for (int i = 0; i < (int) searchMatches.size(); ++i)
        {
            const auto& m = searchMatches[(size_t) i];

            if (m.line < firstLine)
                continue;
            if (m.line > lastLine)
                break; // le occorrenze sono in ordine di posizione, quindi di riga

            const auto a = getCharacterBounds (juce::CodeDocument::Position (codeDocument, m.line, m.column));
            const auto b = getCharacterBounds (juce::CodeDocument::Position (codeDocument, m.line, m.column + (m.end - m.start)));
            const juce::Rectangle<float> r ((float) a.getX(), (float) a.getY(),
                                            (float) juce::jmax (2, b.getX() - a.getX()), lineHeight);

            if (i == currentSearchMatch)
            {
                g.setColour (juce::Colour (0xffff9f1c).withAlpha (0.45f));
                g.fillRoundedRectangle (r, 2.0f);
                g.setColour (juce::Colour (0xffe07b00));
                g.drawRoundedRectangle (r.reduced (0.5f), 2.0f, 1.5f);
            }
            else
            {
                g.setColour (juce::Colour (0xffffe066).withAlpha (0.45f));
                g.fillRoundedRectangle (r, 2.0f);
            }
        }
    }

    if (dragHighlightLine < 0)
        return;

    // Scroll a pixel (CodeView): la Y viene dalla geometria reale della riga.
    const auto y = getCharacterBounds (juce::CodeDocument::Position (codeDocument, dragHighlightLine, 0)).getY();

    g.setColour (juce::Colour (0xff4aa3b8).withAlpha (0.25f));
    g.fillRect (getGutterWidth(), y, getWidth() - getGutterWidth(), getLineHeight());
}

void CsoundCodeEditor::resized()
{
    CodeView::resized();
    updateJumpBackButton();

    // La posizione del popup e' calcolata rispetto al caret al momento in
    // cui viene mostrato: dopo un resize (es. l'utente ridimensiona la
    // finestra) potrebbe non essere piu' corretta, quindi lo si nasconde
    // piuttosto che lasciarlo disegnato nel posto sbagliato. Ricompare
    // comunque alla prossima digitazione.
    hideSuggestions();
}

//==============================================================================
// Riallineamento "live" delle keyword di chiusura blocco. Agganciato al
// CodeDocument (non a insertTextAtCaret) cosi' funziona indipendentemente
// da come il testo arriva sul documento: digitazione normale, IME, undo/
// redo, inserimento programmatico.
void CsoundCodeEditor::codeDocumentTextInserted (const juce::String& newText, int insertIndex)
{
    userOpcodesDirty = true;
    udoHighlightTimer.startTimer (300);
    dismissJumpBackButton();

    // Ricerca attiva: le occorrenze seguono il testo (anche durante un
    // re-indent, un undo o una sostituzione - tranne replaceAll, che
    // ricalcola una volta sola alla fine).
    if (searchQuery.isNotEmpty() && ! suspendSearchRefresh)
        refreshSearchMatches();

    if (isReindenting)
        return;

    // Un inserimento multi-riga (paste, replaceAllContent...) e' gestito
    // riga per riga da chi lo genera: qui ci occupiamo solo del caso
    // "l'utente ha appena completato una parola a inizio riga".
    // Riallineamento UNA volta, quando si finisce di scrivere la keyword
    // (endin / endop a colonna 0 come instr; endif, od, else sotto il loro
    // blocco). Spazi e tab digitati dopo non si toccano: l'utente puo'
    // spostare la riga dove vuole, e scrivere altro sulla riga (un
    // commento...) non la riallinea di nuovo.
    if (! newText.containsChar ('\n') && newText.trim().isNotEmpty())
    {
        const juce::CodeDocument::Position pos (codeDocument, insertIndex);
        const int line = pos.getLineNumber();
        const auto lineText = codeDocument.getLine (line);

        int firstNonWs = 0;
        while (firstNonWs < lineText.length() && (lineText[firstNonWs] == ' ' || lineText[firstNonWs] == '\t'))
            ++firstNonWs;

        int wordEnd = firstNonWs;
        while (wordEnd < lineText.length() && (juce::CharacterFunctions::isLetterOrDigit (lineText[wordEnd]) || lineText[wordEnd] == '_'))
            ++wordEnd;

        const auto word = lineText.substring (firstNonWs, wordEnd).toLowerCase();
        const bool justCompleted = pos.getIndexInLine() + newText.length() == wordEnd;

        static const juce::StringArray dedentWords { "endin", "endop", "endif", "od", "else", "elseif" };

        if (justCompleted && dedentWords.contains (word))
            reindentLine (line);
    }

    updateOpcodeHelp();
}

void CsoundCodeEditor::codeDocumentTextDeleted (int /*startIndex*/, int /*endIndex*/)
{
    userOpcodesDirty = true;
    udoHighlightTimer.startTimer (300);
    dismissJumpBackButton();

    if (searchQuery.isNotEmpty() && ! suspendSearchRefresh)
        refreshSearchMatches();

    // Non serve reagire alle cancellazioni per il re-indent: si ricalcola
    // alla prossima riga toccata da un inserimento. L'help/autocompletamento
    // invece deve aggiornarsi anche qui (es. l'utente cancella l'ultima
    // lettera di un opcode riconosciuto e il popup deve sparire o passare
    // da "help completo" a "suggerimenti").
    updateOpcodeHelp();
}

void CsoundCodeEditor::reindentLine (int lineIndex)
{
    auto& doc = getDocument();
    const auto lineText = doc.getLine (lineIndex);

    int firstNonWs = 0;
    while (firstNonWs < lineText.length()
           && (lineText[firstNonWs] == ' ' || lineText[firstNonWs] == '\t'))
        ++firstNonWs;

    int depth = indentDepthBeforeLine (lineIndex);

    const auto trimmedContent = stripCommentAndTrim (lineText.substring (firstNonWs));

    if (startsWithDedentKeyword (trimmedContent))
        depth = juce::jmax (0, depth - 1);

    {
        const auto w = trimmedContent.upToFirstOccurrenceOf (" ", false, false).upToFirstOccurrenceOf ("\t", false, false).toLowerCase();
        if (w == "endin" || w == "endop" || w == "instr" || w == "opcode") depth = 0;   // sempre allineati fra loro
    }

    const auto newIndent     = juce::String::repeatedString (" ", indentSpaces * depth);
    const auto currentIndent = lineText.substring (0, firstNonWs);

    if (newIndent == currentIndent)
        return;

    const juce::CodeDocument::Position lineStart    (doc, lineIndex, 0);
    const juce::CodeDocument::Position contentStart (doc, lineIndex, firstNonWs);

    const int lineStartOffset    = lineStart.getPosition();
    const int contentStartOffset = contentStart.getPosition();
    const int caretOffsetFromContent = juce::jmax (0, getCaretPos().getPosition() - contentStartOffset);

    isReindenting = true;
    doc.replaceSection (lineStartOffset, contentStartOffset, newIndent);
    isReindenting = false;

    const juce::CodeDocument::Position newCaretPos (doc, lineStartOffset + newIndent.length() + caretOffsetFromContent);
    moveCaretTo (newCaretPos, false);
}

// Incolla di piu' righe: ogni riga incollata prende l'indentazione della
// struttura in cui cade (come Indent sul blocco). Le righe vuote restano
// vuote; il cursore resta dopo il testo incollato.
void CsoundCodeEditor::textPasted (int firstLine, int lastLine)
{
    if (isReadOnly()) return;
    auto& doc = getDocument();
    const int tail = doc.getNumCharacters() - getCaretPos().getPosition();

    for (int line = firstLine; line <= lastLine && line < doc.getNumLines(); ++line)
        if (doc.getLine (line).trim().isNotEmpty())
            reindentLine (line);

    moveCaretTo (juce::CodeDocument::Position (doc, juce::jmax (0, doc.getNumCharacters() - tail)), false);

    // incollato fino a fine riga: la riga vuota dove resta il cursore prende
    // l'indentazione del blocco, come dopo un Return
    const auto caret = getCaretPos();
    const int line = caret.getLineNumber();
    if (line == lastLine && doc.getLine (line).trim().isEmpty() && caret.getIndexInLine() == doc.getLine (line).trimCharactersAtEnd ("\r\n").length())
    {
        const auto indent = juce::String::repeatedString (" ", indentSpaces * indentDepthBeforeLine (line));
        const int start = juce::CodeDocument::Position (doc, line, 0).getPosition();
        isReindenting = true;
        doc.replaceSection (start, caret.getPosition(), indent);
        isReindenting = false;
        moveCaretTo (juce::CodeDocument::Position (doc, start + indent.length()), false);
    }
}

//==============================================================================
// Menu contestuale: Indent / Comment ---------------------------------------
juce::Range<int> CsoundCodeEditor::getSelectedLineRange() const
{
    const auto start = getSelectionStart();
    const auto end   = getSelectionEnd();

    int firstLine = start.getLineNumber();
    int lastLine  = end.getLineNumber();

    if (lastLine > firstLine && end.getIndexInLine() == 0)
        --lastLine;

    return { firstLine, lastLine + 1 };
}

void CsoundCodeEditor::indentSelectedLines()
{
    const auto lines = getSelectedLineRange();
    auto& doc = getDocument();

    doc.newTransaction();

    // Dalla prima all'ultima: ogni riga dipende solo da quelle PRIMA di se'
    // (indentDepthBeforeLine), gia' sistemate quando tocca a lei.
    for (int line = lines.getStart(); line < lines.getEnd() && line < doc.getNumLines(); ++line)
        reindentLine (line);

    doc.newTransaction();
}

bool CsoundCodeEditor::areSelectedLinesCommented() const
{
    const auto lines = getSelectedLineRange();
    auto& doc = getDocument();
    bool anyContent = false;

    for (int line = lines.getStart(); line < lines.getEnd() && line < doc.getNumLines(); ++line)
    {
        const auto text = doc.getLine (line).trim();

        if (text.isEmpty())
            continue;

        anyContent = true;

        if (! text.startsWith (";"))
            return false;
    }

    return anyContent;
}

void CsoundCodeEditor::toggleCommentOnSelectedLines()
{
    const auto lines = getSelectedLineRange();
    auto& doc = getDocument();
    const bool uncomment = areSelectedLinesCommented();

    // Commento: ";" inserito alla colonna di indentazione minima del blocco,
    // cosi' il codice resta allineato e si puo' togliere in modo pulito.
    int minIndent = std::numeric_limits<int>::max();

    for (int line = lines.getStart(); line < lines.getEnd() && line < doc.getNumLines(); ++line)
    {
        const auto text = doc.getLine (line);

        if (text.trim().isEmpty())
            continue;

        int ws = 0;
        while (ws < text.length() && (text[ws] == ' ' || text[ws] == '\t'))
            ++ws;

        minIndent = juce::jmin (minIndent, ws);
    }

    if (minIndent == std::numeric_limits<int>::max())
        return; // solo righe vuote

    doc.newTransaction();
    isReindenting = true; // niente re-indent automatico mentre si inserisce

    // Dall'ultima alla prima: gli offset delle righe precedenti non cambiano.
    for (int line = lines.getEnd() - 1; line >= lines.getStart(); --line)
    {
        if (line >= doc.getNumLines())
            continue;

        const auto text = doc.getLine (line);

        if (text.trim().isEmpty())
            continue;

        const int lineStart = juce::CodeDocument::Position (doc, line, 0).getPosition();

        if (uncomment)
        {
            int ws = 0;
            while (ws < text.length() && (text[ws] == ' ' || text[ws] == '\t'))
                ++ws;

            if (ws < text.length() && text[ws] == ';')
            {
                const int removeLen = (ws + 1 < text.length() && text[ws + 1] == ' ') ? 2 : 1;
                doc.deleteSection (lineStart + ws, lineStart + ws + removeLen);
            }
        }
        else
        {
            doc.insertText (lineStart + minIndent, "; ");
        }
    }

    isReindenting = false;
    doc.newTransaction();

    // Selezione estesa alle righe intere appena toccate, cosi' un secondo
    // toggle agisce sullo stesso blocco.
    const juce::CodeDocument::Position selStart (doc, lines.getStart(), 0);
    const juce::CodeDocument::Position selEnd   (doc, juce::jmin (lines.getEnd(), doc.getNumLines()), 0);
    moveCaretTo (selStart, false);
    moveCaretTo (selEnd, true);
}

//==============================================================================
// Help inline + autocompletamento sugli opcode ---------------------------
void CsoundCodeEditor::setOpcodeSignatures (const juce::Array<CsoundLiveOpcodeInfo>& signatures)
{
    liveSignatureLines.clear();
    allOpcodeNames.clearQuick();

    for (auto& info : signatures)
    {
        if (info.name.isEmpty())
            continue;

        const auto lower = info.name.toLowerCase();
        liveSignatureLines[lower].add (formatSignatureLine (info));

        if (! allOpcodeNames.contains (info.name))
            allOpcodeNames.add (info.name);
    }

    // Gli opcode del manuale restano sempre completabili anche se il motore
    // collegato non li riporta (o non ha ancora riportato nulla).
    for (auto& entry : CsoundOpcodeHelpData::table)
        allOpcodeNames.addIfNotAlreadyThere (juce::String (entry.name));

    allOpcodeNames.sort (true);
}

juce::String CsoundCodeEditor::wordEndingAt (const juce::String& lineText, int indexInLine)
{
    int start = juce::jlimit (0, lineText.length(), indexInLine);
    const int end = start;

    while (start > 0)
    {
        const auto c = lineText[start - 1];

        if (juce::CharacterFunctions::isLetterOrDigit (c) || c == '_')
            --start;
        else
            break;
    }

    return lineText.substring (start, end);
}

juce::String CsoundCodeEditor::wordAroundCaret (const juce::String& lineText, int indexInLine)
{
    // Come wordEndingAt, ma si espande anche dopo l'indice: usata per
    // riconoscere l'opcode "sotto" al caret indipendentemente da dove
    // esattamente e' caduto il click dentro la parola (non solo alla sua
    // fine, come nel caso "appena digitato").
    int start = juce::jlimit (0, lineText.length(), indexInLine);
    int end = start;

    while (start > 0 && (juce::CharacterFunctions::isLetterOrDigit (lineText[start - 1]) || lineText[start - 1] == '_'))
        --start;

    while (end < lineText.length() && (juce::CharacterFunctions::isLetterOrDigit (lineText[end]) || lineText[end] == '_'))
        ++end;

    return lineText.substring (start, end);
}

namespace
{
    // Traduce i caratteri-tipo compatti che Csound usa internamente per
    // descrivere gli argomenti di un opcode (gli stessi che
    // csoundNewOpcodeList riporta in outypes/intypes) in un prefisso di
    // nome di variabile Csound - a/k/i/S/f/w, esattamente come un
    // programma Csound reale chiamerebbe le proprie variabili di quel
    // rate. I significati di base sono documentati nel Csound Reference
    // Manual, capitolo "Types, Constants and Variables"
    // (csound.com/docs/manual/OrchKvar.html, linkato da
    // https://csound.com/docs/manual/index.html): a = audio, k = control,
    // i = init, S = string, f/w = spettrale. I codici per gli argomenti
    // opzionali/multipli (o/p/q/v/j/h per i valori i-rate opzionali con
    // default diversi, x/s per "control o audio" - x e' anche il prefisso
    // che Csound stesso usa per questi argomenti, es. "xamp" - z/Z/y/m/n
    // per liste di lunghezza variabile, B/b per i booleani) sono una
    // convenzione interna stabile di Csound, non descritta opcode per
    // opcode nel manuale ma tradotta qui allo stesso modo.
    juce::String typeCharPrefix (juce::juce_wchar c)
    {
        switch (c)
        {
            case 'a': return "a";
            case 'k': case 'z': case 'B': return "k";
            case 'i': case 'b': case 'm': case 'n':
            case 'o': case 'p': case 'q': case 'v': case 'j': case 'h':
                return "i";
            case 'S': return "S";
            case 'f': return "f";
            case 'w': return "w";
            case 'x': case 's': case 'Z': case 'y': return "x";
            default: return juce::String::charToString (c);
        }
    }

    bool isOptionalTypeChar (juce::juce_wchar c)
    {
        return c == 'o' || c == 'p' || c == 'q' || c == 'v' || c == 'j' || c == 'h';
    }

    // Costruisce un elenco di nomi di variabile fittizi ma plausibili
    // (a1, a2, k3...) da una stringa di caratteri-tipo, cosi' come il
    // manuale elencherebbe argomenti con nomi reali (xamp, kcps...): qui i
    // nomi sono generici perche' csoundNewOpcodeList riporta solo i tipi,
    // non i nomi originali degli argomenti.
    juce::StringArray namedArgsFromTypes (const juce::String& types, bool& outHasOptional)
    {
        juce::StringArray names;
        outHasOptional = false;

        for (int i = 0; i < types.length(); ++i)
        {
            const auto c = types[i];

            // "k[]" (array, es. nelle UDO) -> il nome precedente diventa "k1[]"
            if (c == '[' || c == ']')
            {
                if (c == '[' && ! names.isEmpty())
                    names.set (names.size() - 1, names[names.size() - 1] + "[]");

                continue;
            }

            names.add (typeCharPrefix (c) + juce::String (names.size() + 1));

            if (isOptionalTypeChar (c))
                outHasOptional = true;
        }

        return names;
    }

    // Unisce righe di sintassi multi-variante che differiscono SOLO nel
    // tipo dell'outlet (es. "ares linen xamp, irise, idur, idec" / "kres
    // linen kamp, irise, idur, idec") in una sola riga non ambigua: "xres
    // linen ..." se le varianti sono esattamente a-rate/k-rate (stessa
    // convenzione "x" che Csound usa per gli argomenti in ingresso), oppure
    // "ares/kres/ires ..." con lo slash (non la virgola, che farebbe
    // sembrare un elenco di argomenti distinti) per qualunque altra
    // combinazione. Se le righe differiscono anche nel resto (non solo
    // nell'outlet - es. poscil, dove anche gli argomenti cambiano nome/rate
    // da riga a riga), o se l'opcode non ha un outlet (procedurale),
    // ripiega sulla prima riga: un confronto piu' fine andrebbe oltre quel
    // che una singola riga di help puo' mostrare.
    juce::String combineOutletVariants (const juce::String& multilineSyntax, const juce::String& opcodeName)
    {
        auto lines = juce::StringArray::fromLines (multilineSyntax);
        lines.trim();
        lines.removeEmptyStrings();

        if (lines.isEmpty())
            return {};

        if (lines.size() == 1)
            return lines[0];

        const auto lowerName = opcodeName.toLowerCase();
        juce::StringArray outTokens;
        juce::String restOfFirstLine;

        for (int i = 0; i < lines.size(); ++i)
        {
            const auto words = juce::StringArray::fromTokens (lines[i], " ", "");
            int opcodeIdx = -1;

            for (int w = 0; w < words.size(); ++w)
            {
                if (words[w].toLowerCase() == lowerName)
                {
                    opcodeIdx = w;
                    break;
                }
            }

            // Serve un token prima del nome opcode (l'outlet) perche' la
            // combinazione abbia senso.
            if (opcodeIdx <= 0)
                return lines[0];

            outTokens.addIfNotAlreadyThere (words[0]);

            juce::String rest = words[opcodeIdx];

            for (int w = opcodeIdx + 1; w < words.size(); ++w)
                rest << " " << words[w];

            if (i == 0)
                restOfFirstLine = rest;
            else if (rest != restOfFirstLine)
                return lines[0]; // il resto della firma cambia troppo: niente combinazione
        }

        if (outTokens.size() <= 1)
            return lines[0];

        // "ares, kres" con la virgola e' ambigua (sembra un elenco di DUE
        // argomenti distinti, non due varianti alternative dello stesso
        // outlet): usiamo "/" per dire "l'uno O l'altro", come fa Csound
        // stesso per gli argomenti in ingresso di tipo "x" (xamp = a-rate O
        // k-rate). Se le varianti sono ESATTAMENTE a-rate e k-rate (nessuna
        // i-rate), le collassiamo in un unico token con prefisso "x" invece
        // di scriverle entrambe per intero (es. "xres" invece di
        // "ares/kres") - e' la stessa convenzione che Csound usa per gli
        // argomenti in ingresso, qui applicata anche all'outlet.
        juce::String rateLetters;
        juce::String suffix; // es. "res" in "ares"/"kres" - assunto uguale per ogni variante

        for (auto& token : outTokens)
        {
            if (token.isNotEmpty())
            {
                rateLetters += token.substring (0, 1).toLowerCase();

                if (suffix.isEmpty())
                    suffix = token.substring (1);
            }
        }

        if (rateLetters.length() == 2 && rateLetters.containsChar ('a') && rateLetters.containsChar ('k'))
            return "x" + suffix + " " + restOfFirstLine;

        return outTokens.joinIntoString ("/") + " " + restOfFirstLine;
    }
}

juce::String CsoundCodeEditor::formatSignatureLine (const CsoundLiveOpcodeInfo& info)
{
    // Sintetizza una riga di sintassi nello STESSO formato del Csound
    // Reference Manual (outlet[, outlet] opcode inlet, inlet[, opzionali]),
    // solo con nomi di argomento generici invece di quelli originali (che
    // csoundNewOpcodeList non riporta - solo i tipi). E' garantita
    // corretta nei tipi perche' letta direttamente dal motore collegato, e
    // copre letteralmente ogni opcode disponibile (incluse le varianti
    // polimorfiche di uno stesso opcode, ciascuna una riga).
    bool unusedFlag = false;
    const auto outNames = namedArgsFromTypes (info.outTypes, unusedFlag);

    bool hasOptionalIn = false;
    const auto inNames = namedArgsFromTypes (info.inTypes, hasOptionalIn);

    juce::String line;

    if (! outNames.isEmpty())
        line << outNames.joinIntoString (", ") << " ";

    line << info.name;

    if (! inNames.isEmpty())
    {
        if (! hasOptionalIn)
        {
            line << " " << inNames.joinIntoString (", ");
        }
        else
        {
            // Gli argomenti opzionali in Csound sono sempre in coda:
            // raggruppiamo tutti quelli da quel punto in poi in un'unica
            // parentesi quadra, come fa il manuale (es. "[, ifn, iphs]").
            juce::StringArray required, optional;

            for (int i = 0, n = 0; i < info.inTypes.length(); ++i)
            {
                const auto c = info.inTypes[i];

                if (c == '[' || c == ']')
                    continue;

                (isOptionalTypeChar (c) ? optional : required).add (inNames[n++]);
            }

            line << " ";

            if (! required.isEmpty())
                line << required.joinIntoString (", ");

            line << " [, " << optional.joinIntoString (", ") << "]";
        }
    }

    return line;
}

void CsoundCodeEditor::errorMarkersChanged()
{
    updateOpcodeHelp();
}

void CsoundCodeEditor::updateOpcodeHelp()
{
    auto& doc = getDocument();
    const auto caret = getCaretPos();
    const int line = caret.getLineNumber();

    // Caret su una riga con un errore Csound (vedi CodeView::setErrorMarkers):
    // la barra mostra l'errore invece dell'help dell'opcode. Il segno
    // sparisce appena si modifica la riga, e allora torna l'help normale.
    if (! parameterMode)
    {
        const auto errorMessage = getErrorMessageForLine (line);

        if (errorMessage.isNotEmpty())
        {
            hideSuggestions();
            helpBarHasContent = true;

            if (onOpcodeHelpChanged)
                onOpcodeHelpChanged ("Error - line " + juce::String (line + 1), errorMessage, kErrorHelpCategory);

            return;
        }
    }

    const auto lineText = doc.getLine (line);
    const auto fullWord   = wordAroundCaret (lineText, caret.getIndexInLine());
    const auto prefixWord = wordEndingAt   (lineText, caret.getIndexInLine());

    currentSuggestions.clear();

    // In modalita' parametri la barra resta sull'opcode appena inserito e
    // non compaiono suggerimenti mentre si saltano i token.
    if (parameterMode)
    {
        if (caret.getLineNumber() != parameterLine)
            exitParameterMode();
        else
        {
            hideSuggestions();
            pushSignatureHelp (parameterOpcode);
            return;
        }
    }

    if (fullWord.isEmpty())
    {
        clearOpcodeHelp();
        return;
    }

    const auto lowerFull = fullWord.toLowerCase();

    rescanUserOpcodesIfNeeded();

    // 1) Il caret e' su (dentro o alla fine di) un opcode conosciuto -
    //    che ci sia arrivato digitando, cliccando, o con le freccie -
    //    mostra l'help completo nella barra dedicata.
    const bool isKnownOpcode = findUserOpcode (fullWord) != nullptr
                             || liveSignatureLines.find (lowerFull) != liveSignatureLines.end()
                             || CsoundOpcodeHelpData::find (fullWord) != nullptr;

    if (isKnownOpcode)
    {
        hideSuggestions();
        pushSignatureHelp (fullWord);
        return;
    }

    // 2) Nessuna corrispondenza esatta: se il caret e' alla fine della
    //    parola (non nel mezzo: non ha senso autocompletare cliccando a
    //    meta' di qualcosa che non esiste) e sono stati digitati almeno 2
    //    caratteri, suggerisci i nomi di opcode che iniziano con quel
    //    prefisso (fino a 8, ordine alfabetico).
    if (prefixWord.length() == fullWord.length() && prefixWord.length() >= 2)
        buildSuggestions (prefixWord, 12);

    if (currentSuggestions.isEmpty())
    {
        clearOpcodeHelp();
        return;
    }

    showSuggestions (prefixWord);
}

bool CsoundCodeEditor::hasFunctionalForm (const juce::String& word, const juce::String& category)
{
    // Costrutti del linguaggio (instr/endin, opcode/endop, if/then, goto,
    // xin/xout, intestazione) non hanno una forma funzionale: restano come
    // nel manuale anche con la sintassi moderna attiva.
    static const juce::StringArray noFunctionalForm { "xin", "xout", "goto", "igoto", "kgoto", "tigoto",
                                                      "cigoto", "ckgoto", "cggoto", "cngoto", "cnkgoto", "rigoto",
                                                      "reinit", "rireturn", "timout", "loop_lt", "loop_le",
                                                      "loop_gt", "loop_ge", "looplt", "loople", "loopgt", "loopge" };

    return ! category.startsWith ("Orchestra Syntax") && ! noFunctionalForm.contains (word);
}

juce::String CsoundCodeEditor::syntaxForInsertion (const juce::String& name, const juce::String& manualSyntax) const
{
    // Sintassi nella forma scelta nelle impostazioni (Config > Modern
    // Syntax): classica "outs opcode ins" o funzionale "outs:T = opcode(ins)".
    const auto syntax = manualSyntax.trim();

    if (! modernSyntaxHelp)
        return syntax;

    const auto* manual = CsoundOpcodeHelpData::find (name);
    const juce::String category = manual != nullptr ? juce::String (manual->category) : juce::String();

    return hasFunctionalForm (name, category) ? toModernSyntax (syntax, name).trim() : syntax;
}

void CsoundCodeEditor::pushSignatureHelp (const juce::String& word, const juce::String& syntaxOverride)
{
    juce::String syntax, description, category;

    if (const auto* udo = findUserOpcode (word))
    {
        // UDO del documento corrente: firma ricostruita dalla riga
        // "opcode Nome, outtypes, intypes" (nomi di argomento generici,
        // come per gli opcode riportati solo dal motore).
        syntax = formatSignatureLine ({ udo->name, udo->outTypes, udo->inTypes });
        description = "User-defined opcode, declared at line " + juce::String (udo->line + 1) + " of this file.";
        category = "User-defined opcode";
    }
    else if (const auto* manual = CsoundOpcodeHelpData::find (word))
    {
        // Sintassi del manuale (nomi di argomento reali), descrizione
        // "refpurpose" e categoria: il caso migliore. Le varianti che
        // differiscono solo nell'outlet (ares/kres) vengono fuse in una
        // riga da combineOutletVariants(); altrimenti resta la prima.
        syntax = combineOutletVariants (manual->syntax, manual->name);
        description = manual->description;
        category = manual->category;
    }
    else
    {
        // Opcode non presente nel manuale (es. plugin di terze parti): la
        // riga di sintassi e' la firma di tipo letta dal motore (sempre
        // corretta nei tipi, ma con nomi di argomento generici) e non c'e'
        // descrizione.
        const auto it = liveSignatureLines.find (word.toLowerCase());

        if (it != liveSignatureLines.end() && ! it->second.isEmpty())
            syntax = combineOutletVariants (it->second.joinIntoString ("\n"), word);
        else
            syntax = word;
    }

    // Variante precisa (popup dei suggerimenti) al posto del riassunto
    // delle varianti (combineOutletVariants).
    if (syntaxOverride.isNotEmpty())
        syntax = syntaxOverride.trim();

    if (modernSyntaxHelp && hasFunctionalForm (word, category))
        syntax = toModernSyntax (syntax, word);

    helpBarHasContent = true;

    if (onOpcodeHelpChanged)
        onOpcodeHelpChanged (syntax, description, category);
}

void CsoundCodeEditor::setModernSyntaxHelp (bool shouldUseModernSyntax)
{
    if (modernSyntaxHelp == shouldUseModernSyntax)
        return;

    modernSyntaxHelp = shouldUseModernSyntax;
    updateOpcodeHelp();
}

juce::String CsoundCodeEditor::toModernSyntax (const juce::String& manualLine, const juce::String& opcodeName)
{
    return csoundSyntax::toModernSyntax (manualLine, opcodeName);   // vedi CsoundSyntaxHelpers.h
}

void CsoundCodeEditor::rescanUserOpcodesIfNeeded()
{
    if (! userOpcodesDirty)
        return;

    userOpcodesDirty = false;
    userOpcodes.clearQuick();

    auto& doc = getDocument();
    const int numLines = doc.getNumLines();

    for (int i = 0; i < numLines; ++i)
    {
        const auto trimmed = stripCommentAndTrim (doc.getLine (i));

        if (! trimmed.startsWith ("opcode") || trimmed.length() <= 6 || ! juce::CharacterFunctions::isWhitespace (trimmed[6]))
            continue;

        // "opcode Nome, outtypes, intypes" - outtypes/intypes possono
        // essere 0 (nessun argomento) o mancare del tutto in codice
        // ancora incompleto.
        auto rest = trimmed.substring (6).trim();

        if (rest.isEmpty() || ! (juce::CharacterFunctions::isLetterOrDigit (rest[0]) || rest[0] == '_'))
            continue;

        // Il nome: i caratteri d'identificatore iniziali (sintassi classica
        // "Nome, outtypes, intypes" e Csound 7 "Nome(argomenti):uscite").
        int nameEnd = 0;
        while (nameEnd < rest.length() && (juce::CharacterFunctions::isLetterOrDigit (rest[nameEnd]) || rest[nameEnd] == '_'))
            ++nameEnd;

        UserOpcode udo;
        udo.name = rest.substring (0, nameEnd);
        udo.line = i;

        if (! rest.substring (nameEnd).trimStart().startsWithChar ('('))
        {
            juce::StringArray parts;
            parts.addTokens (rest, ",", "");
            parts.trim();
            udo.outTypes = parts.size() > 1 && parts[1] != "0" ? parts[1] : juce::String();
            udo.inTypes  = parts.size() > 2 && parts[2] != "0" ? parts[2] : juce::String();
        }

        if (udo.name.isNotEmpty() && findUserOpcode (udo.name) == nullptr)
            userOpcodes.add (udo);
    }
}

void CsoundCodeEditor::refreshUserOpcodeHighlight()
{
    auto* csTok = csoundTokeniser;
    if (csTok == nullptr)
        return;

    rescanUserOpcodesIfNeeded();

    juce::StringArray names;
    for (const auto& udo : userOpcodes)
        names.add (udo.name);
    names.sort (false);

    // Righe dentro <CsOptions>...</CsOptions>: li' /* */ non e' un
    // commento per Csound (vedi CsoundTokeniser::setOptionLines).
    juce::Array<juce::Range<int>> optionLines;
    {
        auto& doc = getDocument();
        int openedAt = -1;

        for (int i = 0; i < doc.getNumLines(); ++i)
        {
            const auto lower = doc.getLine (i).toLowerCase();

            if (openedAt < 0)
            {
                const int tag = lower.indexOf ("<csoptions>");
                if (tag >= 0)
                {
                    openedAt = i;
                    if (lower.indexOf (tag, "</csoptions>") >= 0) { optionLines.add ({ i, i + 1 }); openedAt = -1; }
                }
            }
            else if (lower.contains ("</csoptions>"))
            {
                optionLines.add ({ openedAt, i + 1 });
                openedAt = -1;
            }
        }

        if (openedAt >= 0)
            optionLines.add ({ openedAt, doc.getNumLines() });
    }

    const bool udoChanged     = csTok->setUserOpcodes (names);
    const bool optionsChanged = csTok->setOptionLines (optionLines);

    if (udoChanged || optionsChanged)
        retokeniseAll();
}

const CsoundCodeEditor::UserOpcode* CsoundCodeEditor::findUserOpcode (const juce::String& word) const
{
    for (auto& udo : userOpcodes)
        if (udo.name == word)
            return &udo;

    return nullptr;
}

void CsoundCodeEditor::clearOpcodeHelp()
{
    hideSuggestions();

    if (helpBarHasContent)
    {
        helpBarHasContent = false;

        if (onOpcodeHelpChanged)
            onOpcodeHelpChanged ({}, {}, {});
    }
}

void CsoundCodeEditor::showSuggestions (const juce::String& prefix)
{
    suggestionPopup.suggestionPrefix = prefix;
    suggestionPopup.rows.clear();
    suggestionPopup.widestRow = 0;

    for (auto& s : currentSuggestions)
    {
        const auto row = makeSuggestionRow (s.name, s.syntax);
        suggestionPopup.rows.add (row);
        suggestionPopup.widestRow = juce::jmax (suggestionPopup.widestRow, row.length());
    }

    suggestionPopup.selectedIndex = 0; // ogni nuovo filtro riparte dal primo

    positionSuggestionPopup();
    pushSignatureHelpForSelectedSuggestion();
}

void CsoundCodeEditor::pushSignatureHelpForSelectedSuggestion()
{
    // Mentre si naviga la lista dei suggerimenti (freccie, hover del
    // mouse, o semplicemente apparendo con il primo elemento già
    // selezionato) la barra di help deve seguire il suggerimento
    // evidenziato, non restare legata all'ultima parola scritta per
    // intero nel testo - altrimenti durante la digitazione di un prefisso
    // (es. "osc") la barra resterebbe vuota finche' non si accetta un
    // suggerimento, invece di anticipare gia' la firma di quello
    // evidenziato (esattamente come fa CsoundQt).
    if (suggestionPopup.selectedIndex >= 0 && suggestionPopup.selectedIndex < currentSuggestions.size())
    {
        const auto& s = currentSuggestions.getReference (suggestionPopup.selectedIndex);
        pushSignatureHelp (s.name, s.syntax); // la VARIANTE evidenziata, non il riassunto
    }
}

bool CsoundCodeEditor::forceShowSuggestions()
{
    // Invocazione manuale (tasto Esc quando il popup e' chiuso): stessa
    // logica di filtro usata durante la digitazione, ma senza il minimo di
    // 2 caratteri (qui l'utente ha chiesto esplicitamente l'elenco, quindi
    // anche un solo carattere e' un prefisso valido).
    auto& doc = getDocument();
    const auto caret = getCaretPos();
    const auto lineText = doc.getLine (caret.getLineNumber());
    const auto prefixWord = wordEndingAt (lineText, caret.getIndexInLine());

    if (prefixWord.isEmpty())
        return false;

    rescanUserOpcodesIfNeeded();
    buildSuggestions (prefixWord, 12);

    if (currentSuggestions.isEmpty())
        return false;

    showSuggestions (prefixWord);
    return true;
}

//==============================================================================
// Suggerimenti per VARIANTE di sintassi (stile CsoundQt) ------------------
juce::StringArray CsoundCodeEditor::getSyntaxVariants (const juce::String& name)
{
    juce::StringArray lines;

    if (const auto* udo = findUserOpcode (name))
    {
        lines.add (formatSignatureLine ({ udo->name, udo->outTypes, udo->inTypes }));
        return lines;
    }

    if (const auto* manual = CsoundOpcodeHelpData::find (name))
    {
        lines = juce::StringArray::fromLines (manual->syntax);
        lines.trim();
        lines.removeEmptyStrings();

        if (! lines.isEmpty())
            return lines;
    }

    const auto it = liveSignatureLines.find (name.toLowerCase());

    if (it != liveSignatureLines.end() && ! it->second.isEmpty())
        return it->second;

    lines.add (name);
    return lines;
}

void CsoundCodeEditor::buildSuggestions (const juce::String& prefixWord, int maxRows)
{
    currentSuggestions.clear();

    juce::StringArray names;

    // Prima le UDO del file (poche e "vicine" a chi scrive), poi il resto.
    for (auto& udo : userOpcodes)
        if (udo.name.startsWithIgnoreCase (prefixWord) && ! udo.name.equalsIgnoreCase (prefixWord))
            names.addIfNotAlreadyThere (udo.name);

    for (auto& name : allOpcodeNames)
        if (name.startsWithIgnoreCase (prefixWord) && ! name.equalsIgnoreCase (prefixWord))
            names.addIfNotAlreadyThere (name);

    for (auto& name : names)
    {
        for (auto& syntax : getSyntaxVariants (name))
        {
            currentSuggestions.add ({ name, syntax });

            if (currentSuggestions.size() >= maxRows)
                return;
        }
    }
}

juce::String CsoundCodeEditor::makeSuggestionRow (const juce::String& name, const juce::String& syntax) const
{
    // Solo il nome: la sintassi completa della variante evidenziata e' gia'
    // nella barra di help (richiesta esplicita: niente doppioni nel popup).
    // Se lo stesso opcode ha piu' varianti, il rate dell'outlet (":a", ":k",
    // ":i"...) distingue le righe, altrimenti sarebbero identiche.
    int variants = 0;
    for (auto& s : currentSuggestions)
        if (s.name == name)
            ++variants;

    if (variants <= 1)
        return name;

    const auto words = juce::StringArray::fromTokens (syntax.trim(), " ", "");
    juce::String outs;

    for (int w = 0; w < words.size(); ++w)
    {
        if (words[w].equalsIgnoreCase (name))
            break;

        outs << (w > 0 ? " " : "") << words[w];
    }

    if (outs.isEmpty())
        return name;

    const auto rate = outs.startsWith ("g") && outs.length() > 1 ? outs.substring (1, 2) : outs.substring (0, 1);
    return name + "  :" + (rate == "f" ? juce::String ("pvs") : rate);
}

void CsoundCodeEditor::enterParameterMode (int line)
{
    parameterMode = true;
    parameterLine = line;
}

void CsoundCodeEditor::exitParameterMode()
{
    if (! parameterMode)
        return;

    parameterMode = false;
    parameterLine = -1;
    parameterOpcode.clear();
}

bool CsoundCodeEditor::selectParameterToken (bool forward)
{
    // Token = sequenza di caratteri senza separatori; una stringa "..." e'
    // un token unico. Parte dal caret (o dalla selezione corrente).
    auto& doc = getDocument();
    const int line = getCaretPos().getLineNumber();

    if (line != parameterLine)
        return false;

    const auto text = doc.getLine (line).trimEnd();
    const int len = text.length();

    auto isSep = [] (juce::juce_wchar c)
    {
        return c == ' ' || c == '\t' || c == ',' || c == '(' || c == ')' || c == '[' || c == ']' || c == '\\' || c == '=';
    };

    auto tokenEndFrom = [&] (int start) -> int
    {
        if (start < len && text[start] == '"')
        {
            int e = start + 1;
            while (e < len && text[e] != '"') ++e;
            return juce::jmin (len, e + 1);
        }

        int e = start;
        while (e < len && ! isSep (text[e])) ++e;
        return e;
    };

    int start = -1;

    if (forward)
    {
        int i = juce::jmax (getSelectionStart().getIndexInLine(), getSelectionEnd().getIndexInLine());

        // fine del token corrente, poi salta i separatori
        if (i < len && ! isSep (text[i]) && i > 0 && ! isSep (text[i - 1]))
            i = tokenEndFrom (i);

        while (i < len && isSep (text[i])) ++i;

        if (i >= len)
            return false;

        start = i;
    }
    else
    {
        int i = juce::jmin (getSelectionStart().getIndexInLine(), getSelectionEnd().getIndexInLine()) - 1;

        while (i >= 0 && isSep (text[i])) --i;

        if (i < 0)
            return false;

        if (text[i] == '"')
        {
            int s = i - 1;
            while (s >= 0 && text[s] != '"') --s;
            start = juce::jmax (0, s);
        }
        else
        {
            int s = i;
            while (s > 0 && ! isSep (text[s - 1])) --s;
            start = s;
        }
    }

    const int end = tokenEndFrom (start);

    if (end <= start)
        return false;

    selectingParameter = true;
    selectRegion (juce::CodeDocument::Position (doc, line, start), juce::CodeDocument::Position (doc, line, end));
    selectingParameter = false;
    return true;
}

void CsoundCodeEditor::mouseDown (const juce::MouseEvent& e)
{
    exitParameterMode(); // come CsoundQt: un click esce dalla modalita' parametri

    // Cmd+clic (Ctrl+clic su Windows/Linux): Jump to Definition, come Xcode.
    // Se non c'e' niente da raggiungere e' un clic normale.
    if (e.mods.isCommandDown() && ! e.mods.isPopupMenu() && ! e.mods.isShiftDown() && ! e.mods.isAltDown()
        && e.source.isMouse())
    {
        const auto pos = getPositionAt (e.x, e.y);
        if (jumpToDefinitionAt (pos))
        {
            clearDefinitionLink();
            return;
        }
    }
    dismissJumpBackButton();   // un clic normale: si e' passati ad altro
    CodeView::mouseDown (e);
}

//==============================================================================
// Jump to Definition
bool CsoundCodeEditor::definitionAt (const juce::CodeDocument::Position& pos, int& targetLine, int& targetColumn,
                                     int& targetLength, juce::Range<int>* clickedWord)
{
    rescanUserOpcodesIfNeeded();
    auto isOpcode = [this] (const juce::String& w)
    {
        return CsoundOpcodeHelpData::find (w) != nullptr
            || liveSignatureLines.count (w.toLowerCase()) > 0
            || findUserOpcode (w) != nullptr
            || w == "init";
    };

    const int line = pos.getLineNumber();
    const int col  = pos.getIndexInLine();
    const auto target = csoundNav::findDefinition (codeDocument.getAllContent(), line, col, isOpcode);
    if (! target.isValid())
        return false;
    if (target.line == line)
    {
        // gia' sulla definizione stessa (il clic e' sul nome definito)
        if (col >= target.column && col <= target.column + target.length)
            return false;
    }

    targetLine = target.line;
    targetColumn = target.column;
    targetLength = target.length;

    if (clickedWord != nullptr)
    {
        const auto lineText = codeDocument.getLine (line);
        int s = 0, e = 0;
        // dentro una stringa: tutto il contenuto tra virgolette
        int open = -1;
        bool inStr = false;
        for (int i = 0; i < lineText.length() && i <= col; ++i)
            if (lineText[i] == '"') { inStr = ! inStr; open = inStr ? i : -1; }
        if (inStr && open >= 0)
        {
            const int close = lineText.indexOfChar (open + 1, '"');
            s = open + 1; e = close < 0 ? lineText.length() : close;
        }
        else if (! csoundNav::wordAt (lineText, col, s, e))
            return false;
        const int base = juce::CodeDocument::Position (codeDocument, line, 0).getPosition();
        *clickedWord = { base + s, base + e };
    }
    return true;
}

bool CsoundCodeEditor::jumpToDefinitionAt (const juce::CodeDocument::Position& pos)
{
    int line = 0, column = 0, length = 0;
    if (! definitionAt (pos, line, column, length))
        return false;

    // Si torna al punto da cui si e' saltato: dove si e' fatto Cmd+clic (o il
    // menu / il caret per la scorciatoia) - NON il caret di prima, che con
    // Cmd+clic non si e' mosso e puo' essere ovunque (es. in fondo al file).
    auto from = std::make_unique<juce::CodeDocument::Position> (codeDocument, pos.getPosition());
    from->setPositionMaintained (true);
    jumpHistory.push_back (std::move (from));
    if (jumpHistory.size() > 50)
        jumpHistory.erase (jumpHistory.begin());
    jumpBackButtonDismissed = false;
    updateJumpBackButton();
    // sparisce dopo qualche secondo se non serve
    {
        const int generation = ++jumpBackButtonGeneration;
        juce::Component::SafePointer<CsoundCodeEditor> safeThis (this);
        juce::Timer::callAfterDelay (8000, [safeThis, generation]
        {
            if (safeThis != nullptr && safeThis->jumpBackButtonGeneration == generation)
                safeThis->dismissJumpBackButton();
        });
    }

    const juce::CodeDocument::Position start (codeDocument, line, column);
    selectRegion (start, start.movedBy (length));
    // il Cmd+clic non passa da CodeView::mouseDown: senza il focus le
    // scorciatoie (Go Back) andrebbero altrove
   #if ! JUCE_IOS
    if (! hasKeyboardFocus (true))
        grabKeyboardFocus();
   #endif
    // la riga di destinazione verso il centro della vista, non sul bordo
    scrollToLine (juce::jmax (0, line - getNumLinesOnScreen() / 3));
    scrollToKeepCaretOnScreen();
    return true;
}

bool CsoundCodeEditor::jumpBack()
{
    if (jumpHistory.empty())
        return false;
    const int back = jumpHistory.back()->getPosition();
    jumpHistory.pop_back();
    updateJumpBackButton();
    const juce::CodeDocument::Position pos (codeDocument, juce::jlimit (0, codeDocument.getNumCharacters(), back));
    moveCaretTo (pos, false);
    scrollToLine (juce::jmax (0, pos.getLineNumber() - getNumLinesOnScreen() / 3));
    scrollToKeepCaretOnScreen();
    return true;
}

void CsoundCodeEditor::dismissJumpBackButton()
{
    if (jumpBackButtonDismissed && ! jumpBackButton.isVisible())
        return;
    jumpBackButtonDismissed = true;
    jumpBackButton.setVisible (false);
}

void CsoundCodeEditor::updateJumpBackButton()
{
    if (jumpHistory.empty())
    {
        jumpBackButton.setVisible (false);
        return;
    }
    if (jumpBackButtonDismissed)
    {
        jumpBackButton.setVisible (false);
        return;
    }
    const juce::CodeDocument::Position from (codeDocument, juce::jlimit (0, codeDocument.getNumCharacters(), jumpHistory.back()->getPosition()));
    const juce::String text = juce::String (juce::CharPointer_UTF8 ("\xe2\x97\x80  Back to line ")) + juce::String (from.getLineNumber() + 1);
    jumpBackButton.setButtonText (text);
    jumpBackButton.setTooltip ("Go back to where you jumped from ("
                               + CsoundShortcuts::label (CsoundShortcuts::jumpBack()) + ")");
    jumpBackButton.setTitle (text);
    const int h = 26;
    const int w = juce::GlyphArrangement::getStringWidthInt (juce::Font (juce::FontOptions ((float) h * 0.55f)), text) + 28;
    // in alto a destra, lontano dalla barra di scorrimento verticale
    jumpBackButton.setBounds (getWidth() - w - 22, 8, w, h);
    jumpBackButton.setVisible (true);
    jumpBackButton.toFront (false);
}

void CsoundCodeEditor::updateDefinitionLink (juce::Point<int> mousePos, bool commandDown)
{
    juce::Range<int> word;
    int l = 0, c = 0, n = 0;
    if (commandDown && definitionAt (getPositionAt (mousePos.x, mousePos.y), l, c, n, &word))
    {
        if (word != definitionLink)
        {
            definitionLink = word;
            setMouseCursor (juce::MouseCursor::PointingHandCursor);
            repaint();
        }
        return;
    }
    clearDefinitionLink();
}

void CsoundCodeEditor::clearDefinitionLink()
{
    if (definitionLink.isEmpty())
        return;
    definitionLink = {};
    setMouseCursor (juce::MouseCursor::IBeamCursor);
    repaint();
}

void CsoundCodeEditor::mouseMove (const juce::MouseEvent& e)
{
    CodeView::mouseMove (e);
    if (e.source.isMouse())
        updateDefinitionLink (e.getPosition(), e.mods.isCommandDown());
}

void CsoundCodeEditor::mouseExit (const juce::MouseEvent& e)
{
    CodeView::mouseExit (e);
    clearDefinitionLink();
}

void CsoundCodeEditor::modifierKeysChanged (const juce::ModifierKeys& mods)
{
    CodeView::modifierKeysChanged (mods);
    if (isMouseOver (true))
        updateDefinitionLink (getMouseXYRelative(), mods.isCommandDown());
    else
        clearDefinitionLink();
}

void CsoundCodeEditor::moveSuggestionSelection (int delta)
{
    const int count = currentSuggestions.size();

    if (count == 0)
        return;

    suggestionPopup.selectedIndex = ((suggestionPopup.selectedIndex + delta) % count + count) % count;
    suggestionPopup.repaint();
    pushSignatureHelpForSelectedSuggestion();
}

void CsoundCodeEditor::hideSuggestions()
{
    currentSuggestions.clear();
    suggestionPopup.setVisible (false);
}

void CsoundCodeEditor::positionSuggestionPopup()
{
    const auto size = suggestionPopup.computeSize();
    const auto caretRect = getCaretRectangle();

    int x = caretRect.getX();
    int y = caretRect.getBottom() + 4;

    x = juce::jlimit (0, juce::jmax (0, getWidth() - size.x), x);

    // Se non c'e' spazio sotto il caret, mostra il popup sopra invece che
    // tagliato fuori dal bordo inferiore dell'editor.
    if (y + size.y > getHeight())
        y = juce::jmax (0, caretRect.getY() - size.y - 4);

    suggestionPopup.setBounds (x, y, size.x, size.y);
    suggestionPopup.toFront (false);
    suggestionPopup.setVisible (true);
}

void CsoundCodeEditor::acceptSuggestion (Suggestion suggestion)
{
    // Come CsoundQt: la parola parziale viene sostituita dall'INTERA
    // sintassi ("ares oscil xamp, xcps [, ifn, iphs]", o la forma
    // funzionale se e' attiva la sintassi moderna). Se sulla riga c'e' gia'
    // del testo prima della parola (es. "aout = " o un outlet scritto a
    // mano) si inserisce dal nome dell'opcode in poi, senza gli outlet.
    const auto caret = getCaretPos();
    const int line = caret.getLineNumber();
    const auto lineText = codeDocument.getLine (line);
    const auto word = wordEndingAt (lineText, caret.getIndexInLine());

    if (! suggestion.name.startsWithIgnoreCase (word))
        return;

    const int wordStartIndex = caret.getIndexInLine() - word.length();
    const bool textBefore = lineText.substring (0, wordStartIndex).trim().isNotEmpty();

    const juce::String syntax = syntaxForInsertion (suggestion.name, suggestion.syntax);
    juce::String toInsert = syntax;

    if (textBefore)
    {
        if (syntax.contains (" = "))
            toInsert = syntax.fromFirstOccurrenceOf (" = ", false, false).trim();
        else
        {
            // dal nome dell'opcode (come token intero) in poi
            const auto words = juce::StringArray::fromTokens (syntax, " ", "");
            juce::String rest;

            for (int w = 0, found = 0; w < words.size(); ++w)
            {
                if (! found && words[w].equalsIgnoreCase (suggestion.name))
                    found = 1;

                if (found)
                    rest << (rest.isEmpty() ? "" : " ") << words[w];
            }

            if (rest.isNotEmpty())
                toInsert = rest;
        }
    }

    hideSuggestions();

    // Modalita' parametri (attivata PRIMA dell'inserimento, cosi' la barra
    // di help resta su questo opcode e non ricompaiono suggerimenti per
    // l'ultimo token inserito): il primo token della parte inserita viene
    // selezionato, Tab passa ai successivi.
    const bool withParameters = toInsert.containsAnyOf (" ,(");

    if (withParameters)
    {
        parameterOpcode = suggestion.name;
        enterParameterMode (line);
    }

    // Sostituisce la parola parziale con la sintassi (un solo passo di undo).
    selectRegion (juce::CodeDocument::Position (codeDocument, line, wordStartIndex), caret);
    insertTextAtCaret (toInsert);

    if (withParameters)
    {
        moveCaretTo (juce::CodeDocument::Position (codeDocument, line, wordStartIndex), false);
        selectParameterToken (true); // dal caret all'inizio del primo token: lo seleziona
        pushSignatureHelp (suggestion.name);
    }
}

//==============================================================================
CsoundCodeEditor::SuggestionPopup::SuggestionPopup()
{
    // Deve poter ricevere hover/click (per la navigazione col mouse), ma
    // senza MAI diventare focalizzabile da tastiera: niente
    // setWantsKeyboardFocus(true), niente grabKeyboardFocus da nessuna
    // parte in questa classe.
    setInterceptsMouseClicks (true, false);
}

juce::Point<int> CsoundCodeEditor::SuggestionPopup::computeSize() const
{
    // Larghezza in base alla riga piu' lunga (font monospaziato 13 px:
    // ~7.8 px per carattere), con un minimo.
    const int width = juce::jmax (240, 16 + juce::roundToInt ((float) widestRow * 7.8f));

    return { width, 8 + rows.size() * lineHeight };
}

int CsoundCodeEditor::SuggestionPopup::rowIndexAtY (int y) const
{
    const auto index = (y - 6) / lineHeight;
    return (index >= 0 && index < rows.size()) ? index : -1;
}

void CsoundCodeEditor::SuggestionPopup::mouseMove (const juce::MouseEvent& event)
{
    const auto index = rowIndexAtY (event.position.getY());

    if (index >= 0 && onHoverIndex)
        onHoverIndex (index);
}

void CsoundCodeEditor::SuggestionPopup::mouseDown (const juce::MouseEvent& event)
{
    const auto index = rowIndexAtY (event.position.getY());

    if (index >= 0 && onClickIndex)
        onClickIndex (index);
}

void CsoundCodeEditor::SuggestionPopup::mouseExit (const juce::MouseEvent&)
{
    // Lasciamo l'ultima riga evidenziata com'e' (tipicamente quella
    // raggiunta per ultima da tastiera o mouse): uscire col mouse non deve
    // "deselezionare" tutto, altrimenti Invio/Tab non avrebbero piu' un
    // suggerimento ovvio da accettare.
}

void CsoundCodeEditor::SuggestionPopup::paint (juce::Graphics& g)
{
    auto bounds = getLocalBounds().toFloat();

    // Tono caldo (quasi "post-it"), volutamente diverso dal bianco
    // dell'editor sottostante, cosi' il popup si distingue a colpo
    // d'occhio senza bisogno di un'ombra.
    g.setColour (juce::Colour (0xfffdf6e3));
    g.fillRect (bounds);

    g.setColour (juce::Colour (0xffd7c89a));
    g.drawRect (bounds.reduced (0.5f), 1.0f);

    auto area = getLocalBounds().reduced (8, 6);

    const auto monoFont = juce::Font (juce::FontOptions (juce::Font::getDefaultMonospacedFontName(), 13.0f, juce::Font::plain));

    for (int i = 0; i < rows.size(); ++i)
    {
        auto lineArea = area.removeFromTop (lineHeight);

        if (i == selectedIndex)
        {
            g.setColour (juce::Colour (0xffe8d9a8));
            g.fillRect (lineArea.expanded (4, 0));
        }

        const auto& name = rows[i];

        g.setFont (monoFont);
        g.setColour (juce::Colour (0xff5b4636));
        g.drawText (suggestionPrefix, lineArea, juce::Justification::centredLeft, false);

        // Font::getStringWidth/-Float non sono disponibili in questa
        // versione di JUCE: la via raccomandata per misurare il testo e'
        // GlyphArrangement.
        juce::GlyphArrangement glyphs;
        glyphs.addLineOfText (monoFont, suggestionPrefix, 0.0f, 0.0f);
        const auto prefixWidth = (int) std::ceil (glyphs.getBoundingBox (0, -1, true).getWidth());
        auto remainderArea = lineArea.withTrimmedLeft (prefixWidth);

        g.setColour (juce::Colour (0xff8a7a55));
        g.drawText (name.substring (suggestionPrefix.length()), remainderArea, juce::Justification::centredLeft, false);
    }
}

//==============================================================================
// Cerca / Sostituisci - vedi il commento su setSearchQuery in CsoundCodeEditor.h.
void CsoundCodeEditor::setSearchQuery (const juce::String& query, bool matchCase, bool wholeWord)
{
    searchQuery = query;
    searchMatchCase = matchCase;
    searchWholeWord = wholeWord;
    currentSearchMatch = -1;

    refreshSearchMatches();

    // "Cerca mentre scrivi": porta subito in vista l'occorrenza scelta.
    if (currentSearchMatch >= 0)
        selectSearchMatch (currentSearchMatch);
}

void CsoundCodeEditor::clearSearch()
{
    searchQuery.clear();
    searchMatches.clear();
    currentSearchMatch = -1;
    repaint();
    notifySearchResults();
}

void CsoundCodeEditor::refreshSearchMatches()
{
    searchMatches.clear();

    if (searchQuery.isEmpty())
    {
        currentSearchMatch = -1;
        repaint();
        notifySearchResults();
        return;
    }

    // Il testo come array di caratteri (indici = posizioni di
    // CodeDocument): juce::String e' UTF-8, l'accesso per indice sarebbe
    // lineare a ogni chiamata.
    std::vector<juce::juce_wchar> text, query;
    {
        const auto content = codeDocument.getAllContent();
        for (auto p = content.getCharPointer(); ! p.isEmpty(); ++p)
            text.push_back (*p);
        for (auto p = searchQuery.getCharPointer(); ! p.isEmpty(); ++p)
            query.push_back (*p);
    }

    auto fold = [this] (juce::juce_wchar c)
    {
        return searchMatchCase ? c : juce::CharacterFunctions::toLowerCase (c);
    };

    auto isWordChar = [] (juce::juce_wchar c)
    {
        return juce::CharacterFunctions::isLetterOrDigit (c) || c == '_';
    };

    const int n = (int) text.size(), m = (int) query.size();
    int line = 0, lineStart = 0, scanned = 0;

    for (int i = 0; i + m <= n; )
    {
        int k = 0;
        while (k < m && fold (text[(size_t) (i + k)]) == fold (query[(size_t) k]))
            ++k;

        bool found = (k == m);

        if (found && searchWholeWord)
            found = (i == 0 || ! isWordChar (text[(size_t) (i - 1)]))
                 && (i + m == n || ! isWordChar (text[(size_t) (i + m)]));

        if (! found)
        {
            ++i;
            continue;
        }

        for (; scanned < i; ++scanned)
            if (text[(size_t) scanned] == '\n')
            {
                ++line;
                lineStart = scanned + 1;
            }

        searchMatches.push_back ({ i, i + m, line, i - lineStart });
        i += m; // occorrenze non sovrapposte
    }

    // Occorrenza corrente: la prima che inizia alla selezione/caret o dopo,
    // cosi' "Next" e la digitazione nel campo proseguono da dove si e'.
    currentSearchMatch = -1;

    if (! searchMatches.empty())
    {
        const auto selection = getHighlightedRegion();
        const int anchor = selection.isEmpty() ? getCaretPos().getPosition() : selection.getStart();

        currentSearchMatch = 0;
        for (int i = 0; i < (int) searchMatches.size(); ++i)
            if (searchMatches[(size_t) i].start >= anchor)
            {
                currentSearchMatch = i;
                break;
            }
    }

    repaint();
    notifySearchResults();
}

void CsoundCodeEditor::selectSearchMatch (int index)
{
    if (index < 0 || index >= (int) searchMatches.size())
        return;

    currentSearchMatch = index;
    const auto& m = searchMatches[(size_t) index];

    // selectRegion sposta anche il caret, e quindi la vista, sull'occorrenza.
    selectRegion (juce::CodeDocument::Position (codeDocument, m.start),
                  juce::CodeDocument::Position (codeDocument, m.end));
    repaint();
    notifySearchResults();
}

void CsoundCodeEditor::selectNextSearchMatch()
{
    if (searchMatches.empty())
        return;

    // Se la corrente e' gia' selezionata si passa alla successiva,
    // altrimenti (l'utente ha spostato il caret) si seleziona quella scelta
    // dal caret.
    const auto selection = getHighlightedRegion();
    const auto& cur = searchMatches[(size_t) juce::jmax (0, currentSearchMatch)];
    const bool onCurrent = selection.getStart() == cur.start && selection.getEnd() == cur.end;

    selectSearchMatch (onCurrent ? (currentSearchMatch + 1) % (int) searchMatches.size()
                                 : juce::jmax (0, currentSearchMatch));
}

void CsoundCodeEditor::selectPreviousSearchMatch()
{
    if (searchMatches.empty())
        return;

    const int count = (int) searchMatches.size();
    selectSearchMatch ((juce::jmax (0, currentSearchMatch) - 1 + count) % count);
}

bool CsoundCodeEditor::replaceCurrentSearchMatch (const juce::String& replacement)
{
    if (currentSearchMatch < 0 || currentSearchMatch >= (int) searchMatches.size())
        return false;

    const auto m = searchMatches[(size_t) currentSearchMatch];
    const int resumeFrom = m.start + replacement.length();

    // Una transazione dedicata = un solo passo di undo.
    codeDocument.newTransaction();
    codeDocument.replaceSection (m.start, m.end, replacement);
    codeDocument.newTransaction();

    // Le occorrenze sono gia' state ricalcolate dal listener: si passa alla
    // prima DOPO il testo appena inserito (evita di risostituire dentro la
    // sostituzione stessa, es. "a" -> "aa").
    for (int i = 0; i < (int) searchMatches.size(); ++i)
        if (searchMatches[(size_t) i].start >= resumeFrom)
        {
            selectSearchMatch (i);
            return true;
        }

    if (! searchMatches.empty())
        selectSearchMatch (0);
    else
        notifySearchResults();

    return true;
}

int CsoundCodeEditor::replaceAllSearchMatches (const juce::String& replacement)
{
    if (searchMatches.empty())
        return 0;

    const auto matches = searchMatches; // copia: il listener e' sospeso, ma per sicurezza
    const int count = (int) matches.size();

    suspendSearchRefresh = true;
    codeDocument.newTransaction();

    // Dall'ultima alla prima: gli indici delle precedenti restano validi.
    for (int i = count - 1; i >= 0; --i)
        codeDocument.replaceSection (matches[(size_t) i].start, matches[(size_t) i].end, replacement);

    codeDocument.newTransaction();
    suspendSearchRefresh = false;

    refreshSearchMatches();
    return count;
}
