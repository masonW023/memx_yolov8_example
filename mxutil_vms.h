#pragma once

#include <string>
#include <vector>
#include <fstream>
#include "mxutil_input_source.h"
#include "mxutil_gui_view.h"

using namespace std;

typedef struct
{
    int num_chs;
    int video_predecoded_frames;
    int screen_idx;
    std::vector<int> group_id;
    float inf_confidence;
    float inf_iou;
    std::string dfp_file;
    std::string logo_file;
    std::string model_name;
    std::vector<VideoInputSource_s> video_inputs;
    int usbCam_width;
    int usbCam_height;
    int usbCam_fps;
    int video_fps;
} VmsCfg;

void ReadVmsConfigFromFile(const char *cfg_path, VmsCfg &config);
void InitCapFunc(VmsCfg config, int idx, InputSource **stream_cap, int disp_width, int disp_height, int model_input_height);
void InitCaps(DisplayScreen *screen, VmsCfg &config, vector<InputSource *> &caps, int model_input_height);