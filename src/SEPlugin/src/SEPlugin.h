#pragma once
#include <compiler/Definitions.h>
#include <sc/IPlugin.h>
#include <functional>

#ifdef MU_WINDOWS
    #ifdef PLUGIN_EXPORTS
    #define PLUGIN_API __declspec(dllexport)
    #else
    #define PLUGIN_API __declspec(dllimport)
    #endif
#else
    #ifdef PLUGIN_EXPORTS
    #define PLUGIN_API __attribute__((visibility("default")))
    #else
    #define PLUGIN_API
    #endif
#endif


struct SEOptions
{
   
    td::String          modelName       = "SE Model";
    td::INT4            maxIter         = 100;
    float               tolerance       = 1e-6f;
   
    double              injDeviation     = 0.02;
    double              branchDeviation  = 0.02;
    double              voltageDeviation = 0.002;
   
    double              injWeight        = 10.0;
    double              branchWeight     = 10.0;
    double              voltageWeight    = 1.0;
    double              zeroInjWeight    = 100.0;
    
    double              voltageMeasurementRatio = 1.0;
    double              injectionMeasurementRatio = 1.0;
    double              branchMeasurementRatio = 0.5;

};
typedef SEOptions Options;

using ProgressCallback = std::function<void(double)>;

void onClosedPluginWindow();


bool createModel(
    const td::String&       inputFileName,
    const td::String&       outFileName,
    const td::String&       resultFileName,
    sc::IPlugin*            pIPlugin,
    const SEOptions&        options,
    td::String&             status,
    const ProgressCallback& onProgress);
