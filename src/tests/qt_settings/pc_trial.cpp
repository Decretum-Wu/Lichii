// SPDX-License-Identifier: GPL-3.0-or-later

#include <QCoreApplication>
#include "common/fs/path_util.h"
#include "lichii/nx2_switches.h"
#include "lichii/pc_trial.h"
#include "qt_common/config/qt_config.h"
#include "qt_common/config/uisettings.h"

int main(int argc, char* argv[]) {
    if (qgetenv("LICHII_PC_TRIAL") != "0000000000000001" ||
        qgetenv("LICHII_TEST_FIXTURE") != "pc-trial-synthetic-v1") {
        return 1;
    }
    QCoreApplication app{argc, argv};
    LoadNx2Switches(argv[0]);
    Common::FS::CreateEdenPaths();
    QtConfig global;
    if (!PcTrial::Check(PcTrial::Stage::Global)) {
        return 2;
    }
    const auto& values = Settings::values;
    if (values.scaling_filter.GetValue() != Settings::ScalingFilter::Fsr3 ||
        values.gpu_accuracy.GetValue() != Settings::GpuAccuracy::Low ||
        values.nvdec_emulation.GetValue() != Settings::NvdecEmulation::Gpu ||
        !values.async_presentation.GetValue() || !values.use_asynchronous_shaders.GetValue() ||
        values.device_name.GetValue() != "Lichii" || values.eden_username.GetValue() != "Lichii") {
        return 6;
    }
    UISettings::values.recent_files.prepend(QStringLiteral("/game/title.nup"));
    QtConfig per_game{"0000000000000001", Config::ConfigType::PerGameConfig};
    if (PcTrial::Check(PcTrial::Stage::PerGame, "/game/title.nup", 2) ||
        !PcTrial::Check(PcTrial::Stage::PerGame, "/game/title.nup", 1)) {
        return 3;
    }
    Common::FS::SetEdenPath(Common::FS::EdenPath::ScreenshotsDir, "/protected");
    if (PcTrial::Check(PcTrial::Stage::BeforeLoad, "/game/title.nup")) {
        return 4;
    }
    Common::FS::SetEdenPath(Common::FS::EdenPath::ScreenshotsDir, "/trial/user/screenshots");
    return PcTrial::Check(PcTrial::Stage::BeforeLoad, "/game/title.nup") ? 0 : 5;
}
