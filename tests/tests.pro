# Tests unitaires : qmake tests/tests.pro && make && ./tst_core
QT += core gui widgets network svg testlib gui-private qml
CONFIG += c++17 console testcase
TARGET = tst_core
INCLUDEPATH += ..
SOURCES += tst_core.cpp ../src/core/ScriptRunner.cpp ../src/core/RRunner.cpp ../src/core/ChrBuilder.cpp ../src/core/Provenance.cpp ../src/core/Stratigraphy.cpp ../src/core/DecisionTree.cpp ../src/core/Report.cpp ../src/core/Calculator.cpp ../src/core/ChronoResults.cpp ../src/core/ConversationStore.cpp ../src/ui/HistoryPanel.cpp ../src/skills/SkillManager.cpp ../src/skills/Lexicon.cpp ../src/ui/FigurePanel.cpp ../src/ui/ChrScene.cpp ../src/ui/HelpView.cpp ../src/core/MathText.cpp ../src/core/SecretStore.cpp ../src/core/AutoTune.cpp ../src/core/Spreadsheet.cpp ../src/core/DocxWriter.cpp ../src/core/Suggestions.cpp ../src/llm/RemoteApi.cpp ../src/llm/RemoteEngine.cpp ../src/llm/ToolsProbe.cpp ../src/llm/CpuTopology.cpp ../src/ui/SettingsDialog.cpp ../src/ui/ChatView.cpp ../mcp/McpServer.cpp
HEADERS += ../src/core/ScriptRunner.h ../src/core/RRunner.h ../src/core/ChronoResults.h ../src/core/ConversationStore.h ../src/ui/HistoryPanel.h ../src/core/ChatText.h ../src/core/ChrBuilder.h ../src/core/Provenance.h ../src/core/Stratigraphy.h ../src/core/DecisionTree.h ../src/core/Report.h ../src/core/Calculator.h ../src/skills/SkillManager.h ../src/skills/Lexicon.h ../src/ui/FigurePanel.h ../src/ui/ChrScene.h ../src/ui/HelpView.h ../src/core/MathText.h ../src/core/SecretStore.h ../src/core/AutoTune.h ../src/core/Spreadsheet.h ../src/core/DocxWriter.h ../src/core/Suggestions.h ../src/llm/RemoteApi.h ../src/llm/RemoteEngine.h ../src/llm/ToolsProbe.h ../src/llm/CpuTopology.h ../src/ui/SettingsDialog.h ../src/ui/ChatView.h ../mcp/McpServer.h
INCLUDEPATH += ../src/methods/common
RESOURCES += ../resources/resources.qrc
include(../src/methods/methods.pri)
