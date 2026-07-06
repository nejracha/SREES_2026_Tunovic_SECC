#pragma once
#include <gui/View.h>
#include <gui/Label.h>
#include <gui/LineEdit.h>
#include <gui/NumericEdit.h>
#include <gui/GridLayout.h>
#include <gui/GridComposer.h>
#include "SEPlugin.h"

class ViewOptions : public gui::View
{
private:
protected:
    gui::Label       _lblMaxIter;
    gui::NumericEdit _neMaxIter;
    gui::Label       _lblTolerance;
    gui::NumericEdit _neTolerance;
    gui::Label       _lblSigmaInj;
    gui::NumericEdit _neSigmaInj;
    gui::Label       _lblSigmaBranch;
    gui::NumericEdit _neSigmaBranch;
    gui::Label       _lblSigmaVoltage;
    gui::NumericEdit _neSigmaVoltage;
    gui::Label       _lblWeightInj;
    gui::NumericEdit _neWeightInj;
    gui::Label       _lblWeightBranch;
    gui::NumericEdit _neWeightBranch;
    gui::Label       _lblWeightVoltage;
    gui::NumericEdit _neWeightVoltage;
    gui::Label       _lblWeightZeroInj;
    gui::NumericEdit _neWeightZeroInj;
    gui::Label       _lblVoltageRatio;
    gui::NumericEdit _neVoltageRatio;
    gui::Label       _lblInjectionRatio;
    gui::NumericEdit _neInjectionRatio;
    gui::Label       _lblBranchRatio;
    gui::NumericEdit _neBranchRatio;
    gui::GridLayout  _gl;
    SEOptions        _options;

public:
    ViewOptions()
    : _lblMaxIter("maxIter:")
    , _neMaxIter(td::real8)
    , _lblTolerance("tolerance:")
    , _neTolerance(td::real8)
    , _lblSigmaInj("sigma_PQ:")
    , _neSigmaInj(td::real8)
    , _lblSigmaBranch("sigma_flow:")
    , _neSigmaBranch(td::real8)
    , _lblSigmaVoltage("sigma_V:")
    , _neSigmaVoltage(td::real8)
    , _lblWeightInj("w_PQ:")
    , _neWeightInj(td::real8)
    , _lblWeightBranch("w_flow:")
    , _neWeightBranch(td::real8)
    , _lblWeightVoltage("w_V:")
    , _neWeightVoltage(td::real8)
    , _lblWeightZeroInj("w_zeroInj:")
    , _neWeightZeroInj(td::real8)
    , _lblVoltageRatio("meas_V:")
    , _neVoltageRatio(td::real8)
    , _lblInjectionRatio("meas_PQ:")
    , _neInjectionRatio(td::real8)
    , _lblBranchRatio("meas_flow:")
    , _neBranchRatio(td::real8)
    , _gl(12, 2)
    {
        _neMaxIter.setValue((double)_options.maxIter);
        _neTolerance.setValue((double)_options.tolerance);
        _neSigmaInj.setValue(_options.injDeviation);
        _neSigmaBranch.setValue(_options.branchDeviation);
        _neSigmaVoltage.setValue(_options.voltageDeviation);
        _neWeightInj.setValue(_options.injWeight);
        _neWeightBranch.setValue(_options.branchWeight);
        _neWeightVoltage.setValue(_options.voltageWeight);
        _neWeightZeroInj.setValue(_options.zeroInjWeight);
        _neVoltageRatio.setValue(_options.voltageMeasurementRatio);
        _neInjectionRatio.setValue(_options.injectionMeasurementRatio);
        _neBranchRatio.setValue(_options.branchMeasurementRatio);

        gui::GridComposer gc(_gl);
        gc.appendRow(_lblMaxIter)  << _neMaxIter;
        gc.appendRow(_lblTolerance) << _neTolerance;
        gc.appendRow(_lblSigmaInj) << _neSigmaInj;
        gc.appendRow(_lblSigmaBranch) << _neSigmaBranch;
        gc.appendRow(_lblSigmaVoltage) << _neSigmaVoltage;
        gc.appendRow(_lblWeightInj) << _neWeightInj;
        gc.appendRow(_lblWeightBranch) << _neWeightBranch;
        gc.appendRow(_lblWeightVoltage) << _neWeightVoltage;
        gc.appendRow(_lblWeightZeroInj) << _neWeightZeroInj;
        gc.appendRow(_lblVoltageRatio) << _neVoltageRatio;
        gc.appendRow(_lblInjectionRatio) << _neInjectionRatio;
        gc.appendRow(_lblBranchRatio) << _neBranchRatio;

        setLayout(&_gl);
    }

    const SEOptions& getOptions()
    {
        auto clampRatio = [](double value) {
            if (value < 0.0) return 0.0;
            if (value > 1.0) return 1.0;
            return value;
        };
        _options.maxIter          = (td::INT4)_neMaxIter.getValue().r8Val();
        _options.tolerance        = (float)_neTolerance.getValue().r8Val();
        _options.injDeviation     = _neSigmaInj.getValue().r8Val();
        _options.branchDeviation  = _neSigmaBranch.getValue().r8Val();
        _options.voltageDeviation = _neSigmaVoltage.getValue().r8Val();
        _options.injWeight        = _neWeightInj.getValue().r8Val();
        _options.branchWeight     = _neWeightBranch.getValue().r8Val();
        _options.voltageWeight    = _neWeightVoltage.getValue().r8Val();
        _options.zeroInjWeight    = _neWeightZeroInj.getValue().r8Val();
        _options.voltageMeasurementRatio = clampRatio(_neVoltageRatio.getValue().r8Val());
        _options.injectionMeasurementRatio = clampRatio(_neInjectionRatio.getValue().r8Val());
        _options.branchMeasurementRatio = clampRatio(_neBranchRatio.getValue().r8Val());
        return _options;
    }
};
