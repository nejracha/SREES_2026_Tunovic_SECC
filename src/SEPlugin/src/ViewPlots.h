#pragma once
#include <gui/View.h>
#include <gui/Label.h>
#include <gui/TextEdit.h>
#include <gui/GridLayout.h>
#include <gui/GridComposer.h>
#include <fo/FileOperations.h>

class ViewPlots : public gui::View
{
private:
    gui::Label      _lblInfo;
    gui::Label      _lblVmodl;
    gui::TextEdit   _teVmodl;
    gui::GridLayout _gl;

public:
    ViewPlots()
    : _lblInfo("After running the converter, the visual model (.vmodl) content\n"
               "is shown below. Load the .vmodl file in dtwin to view plots:\n"
               "  Voltage magnitudes per bus  |  WLS residual convergence\n"
               "  Measured vs. estimated power injections")
    , _lblVmodl("Visual model (.vmodl):")
    , _gl(3, 1)
    {
        _teVmodl.setAsReadOnly();
        _teVmodl.setText("(run converter to generate)");

        gui::GridComposer gc(_gl);
        gc.appendRow(_lblInfo,  0);
        gc.appendRow(_lblVmodl, 0);
        gc.appendRow(_teVmodl,  0);

        setLayout(&_gl);
    }

    void notifyResultsReady(const td::String& dmodlPath)
    {
        if (dmodlPath.isEmpty()) return;
        td::String vmodlPath = fo::replaceFileExtension<false>(dmodlPath, ".vmodl");
        if (fo::fileExists(vmodlPath))
        {
            td::String content;
            if (fo::loadFileContent(vmodlPath, content))
            {
                _teVmodl.setText(content);
                _lblInfo.setTitle(
                    "Visual model generated successfully.\n"
                    "Load the .vmodl file in dtwin to view interactive plots.");
            }
        }
        else
        {
            _teVmodl.setText("(no .vmodl file found)");
        }
    }
};