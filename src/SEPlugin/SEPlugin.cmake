set(SEPLUGIN_NAME SEPlugin)				#Naziv prvog projekta u solution-u

file(GLOB SEPLUGIN_CPP_COMMON_SOURCES  ${CMAKE_CURRENT_LIST_DIR}/src/*.cpp)
file(GLOB SEPLUGIN_CPP_COMMON_INCS  ${CMAKE_CURRENT_LIST_DIR}/src/*.h)
file(GLOB SEPLUGIN_INC_GUI  ${NATID_SDK_INC}/gui/*.h)
file(GLOB SEPLUGIN_INC_TD  ${NATID_SDK_INC}/td/*.h)
file(GLOB SEPLUGIN_INC_CNT  ${NATID_SDK_INC}/cnt/*.h)
file(GLOB SEPLUGIN_INC_MU  ${NATID_SDK_INC}/mu/*.h)
file(GLOB SEPLUGIN_INC_MEM  ${NATID_SDK_INC}/mem/*.h)
file(GLOB SEPLUGIN_INC_FO ${NATID_SDK_INC}/fo/*.h)
file(GLOB SEPLUGIN_INC_SC ${NATID_SDK_INC}/sc/*.h)
file(GLOB SEPLUGIN_INC_SYST ${NATID_SDK_INC}/syst/*.h)
file(GLOB SEPLUGIN_INC_DENSE ${NATID_SDK_INC}/dense/*.h)
file(GLOB SEPLUGIN_INC_SPARSE ${NATID_SDK_INC}/sparse/*.h)

# add shared library (plugin is a shared executatable binary file)
add_library(${SEPLUGIN_NAME} SHARED ${SEPLUGIN_CPP_COMMON_SOURCES} ${SEPLUGIN_INC_GUI} ${SEPLUGIN_CPP_COMMON_INCS} 
							${SEPLUGIN_INC_TD} ${SEPLUGIN_INC_SYST} 
							${SEPLUGIN_INC_CNT} ${SEPLUGIN_INC_MU} ${SEPLUGIN_INC_MEM} ${SEPLUGIN_INC_FO}
							${SEPLUGIN_INC_SC} ${SEPLUGIN_INC_DENSE} ${SEPLUGIN_INC_SPARSE})

source_group("inc\\inc"        FILES ${SEPLUGIN_CPP_COMMON_INCS})
source_group("inc\\gui"        FILES ${SEPLUGIN_INC_GUI})
source_group("inc\\td"        FILES ${SEPLUGIN_INC_TD})
source_group("inc\\cnt"        FILES ${SEPLUGIN_INC_CNT})
source_group("inc\\dense"        FILES ${SEPLUGIN_INC_DENSE})
source_group("inc\\mu"        FILES ${SEPLUGIN_INC_MU})
source_group("inc\\mem"        FILES ${SEPLUGIN_INC_MEM})
source_group("inc\\fo"        FILES ${SEPLUGIN_INC_FO})
source_group("inc\\sc"        FILES ${SEPLUGIN_INC_SC})
source_group("inc\\sparse"        FILES ${SEPLUGIN_INC_SPARSE})
source_group("inc\\syst"        FILES ${SEPLUGIN_INC_SYST})

source_group("src\\cpp"			FILES ${SEPLUGIN_CPP_COMMON_SOURCES})

target_link_libraries(${SEPLUGIN_NAME} debug ${MU_LIB_DEBUG} optimized ${MU_LIB_RELEASE} 
										debug ${MATRIX_LIB_DEBUG} optimized ${MATRIX_LIB_RELEASE}
									  debug ${NATGUI_LIB_DEBUG} optimized ${NATGUI_LIB_RELEASE})
									
target_compile_definitions(${SEPLUGIN_NAME} PUBLIC PLUGIN_EXPORTS)

#setIDEPropertiesForLib(${SEPLUGIN_NAME})
