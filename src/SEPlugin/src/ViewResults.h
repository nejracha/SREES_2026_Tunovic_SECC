#pragma once
#include <gui/View.h>
#include <gui/Label.h>
#include <gui/LineEdit.h>
#include <gui/TextEdit.h>
#include <gui/GridLayout.h>
#include <gui/GridComposer.h>
#include <fo/FileOperations.h>
#include <cstring>

class ViewResults : public gui::View
{
private:
    gui::Label      _lblSummary;
    gui::LineEdit   _leSummary;
    gui::Label      _lblDigital;
    gui::TextEdit   _teDigital;
    gui::Label      _lblVisual;
    gui::TextEdit   _teVisual;
    gui::GridLayout _gl;

public:
    ViewResults()
    : _lblSummary("Summary:")
    , _lblDigital("Digital model (.dmodl):")
    , _lblVisual("Visual model (.vmodl):")
    , _gl(6, 1)
    {
        _leSummary.setAsReadOnly();
        _teDigital.setAsReadOnly();
        _teVisual.setAsReadOnly();
        _leSummary.setText("No results yet. Run the converter first.");

        gui::GridComposer gc(_gl);
        gc.appendRow(_lblSummary);
        gc.appendRow(_leSummary);
        gc.appendRow(_lblDigital);
        gc.appendRow(_teDigital, 0);
        gc.appendRow(_lblVisual);
        gc.appendRow(_teVisual,  0);

        setLayout(&_gl);
    }

    void loadResults(const td::String& dmodlPath)
    {
        if (dmodlPath.isEmpty() || !fo::fileExists(dmodlPath))
        {
            _leSummary.setText("ERROR: Output file not found.");
            return;
        }

        td::String content;
        if (fo::loadFileContent(dmodlPath, content))
        {
            _teDigital.setText(content);

            // Count state variables and Y-params for summary
            int nVars = 0, nYParams = 0;
            const char* p = content.c_str();
            while (p && *p)
            {
                const char* nl = std::strchr(p, '\n');
                size_t len = nl ? (size_t)(nl - p) : std::strlen(p);
                // Check for voltage variable lines: "\tv_"
                if (len > 2 && p[0] == '\t' && p[1] == 'v' && p[2] == '_')
                    ++nVars;
                // Check for admittance param lines: "\tY_"
                if (len > 2 && p[0] == '\t' && p[1] == 'Y' && p[2] == '_')
                    ++nYParams;
                p = nl ? nl + 1 : nullptr;
            }

            td::MutableString summary;
            summary.appendFormat(
                "Output: %s  |  State vars: %d  |  Y-params: %d",
                dmodlPath.c_str(), nVars, nYParams);
            _leSummary.setText(td::String(summary.c_str()));
        }

        // Load .vmodl if it exists
        td::String vmodlPath = fo::replaceFileExtension<false>(dmodlPath, ".vmodl");
        if (fo::fileExists(vmodlPath))
        {
            td::String vContent;
            if (fo::loadFileContent(vmodlPath, vContent))
                _teVisual.setText(vContent);
        }
        else
        {
            _teVisual.setText("(no .vmodl generated)");
        }
    }
};