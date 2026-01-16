#include <stdio.h>
#include <signal.h>
#include <thread>
#include <chrono>
#include <iostream>
#include <opencv2/opencv.hpp>
#include <atomic>

#include "dfp.h"
#include "memx/memx.h"
#include "mxutil_input_source.h"
#include "mxutil_gui_view.h"
#include "mxutil_vms.h"
#include "mxutil_yolov8.h"
#include "mxutil_fifo_queue.h"

#define ASYNC_INFERENCE

constexpr int kMaxNumChannels = 100;
constexpr int kFpsCountMax = 120;
constexpr char kDefaultConfigPath[] = "../config/setup.txt";
constexpr int kNumBuffersPerChannel = 6;
constexpr int kMaxNumFramesInQueue = 3; // < kNumBuffersPerChannel


///////////////// below for parsing DFP ////////////////

struct dfp_dim_t
{
    int w;
    int h;
    int c;
};

struct dfp_info_t
{
    int num_chips;
    int num_input;
    int num_output;

    dfp_dim_t input[32];
    dfp_dim_t output[32];
};

dfp_info_t g_modelInfo;

static void parse_mxm_dfp(const char *dfp_path, dfp_info_t *dfpInfo)
{
    Dfp::DfpObject dfp_context(dfp_path);
    Dfp::DfpMeta dfp_meta = dfp_context.get_dfp_meta();

    Dfp::PortInfo *in_ports[32];
    Dfp::PortInfo *out_ports[32];

    for (int i = 0; i < dfp_meta.num_used_inports; i++)
        in_ports[i] = dfp_context.input_port(i);
    for (int i = 0; i < dfp_meta.num_used_outports; i++)
        out_ports[i] = dfp_context.output_port(i);

    dfpInfo->num_chips = dfp_meta.num_chips;
    dfpInfo->num_input = dfp_meta.num_used_inports;
    dfpInfo->num_output = dfp_meta.num_used_outports;

    for (int i = 0; i < dfpInfo->num_input; i++)
    {
        dfpInfo->input[i].w = in_ports[i]->dim_w;
        dfpInfo->input[i].h = in_ports[i]->dim_h;
        dfpInfo->input[i].c = in_ports[i]->dim_c;
    }

    for (int i = 0; i < dfpInfo->num_output; i++)
    {
        dfpInfo->output[i].w = out_ports[i]->dim_w;
        dfpInfo->output[i].h = out_ports[i]->dim_h;
        dfpInfo->output[i].c = out_ports[i]->dim_c;
    }
}

/////////////////  above for parsing DFP ////////////////

// Structure to hold channel-related information
struct ChannelObject
{
    InputSource *input_source; // input capture device, could be usb-cam, ip-cam, or video
    DisplayScreen *screen;     // associated with a specific screen
    uint32_t disp_width;
    uint32_t disp_height;
    int frame_count;
    float fps_number;
    std::chrono::milliseconds start_ms;
    std::unique_ptr<YOLOv8> yolov8_handle;
    std::mutex mtx;
    std::condition_variable cv_producer, cv_consumer;
    std::queue<cv::Mat *> disp_frames; // sync queue between in/out callback
};

// Global variables
ChannelObject g_chan_objs[kMaxNumChannels];
VmsCfg g_config;
std::vector<InputSource *> g_input_sources;
mxutil_fifo_queue<uint16_t **> g_input_data_buffer;
mxutil_fifo_queue<uint16_t **> g_output_data_buffer;
mxutil_fifo_queue<pair<uint16_t **, int>> g_accl_input_queue;
mxutil_fifo_queue<uint16_t **> g_accl_output_queues[kMaxNumChannels];
mxutil_fifo_queue<int> g_inference_tags;
std::atomic<uint64_t> g_frame_count(0);
int g_duration_in_secs = 5;
bool g_is_running = true;
GuiView *g_gui = NULL;

void signalHandler(int /*pSignal*/)
{
    g_is_running = false;
    if (g_gui)
        g_gui->Exit();
}

template <typename T>
void allocate_memory_model_input_output(dfp_info_t &model_info, T ***pInput_data, T ***pOutput_data)
{
    *pInput_data = (T **)calloc(model_info.num_input, sizeof(T *));
    if (*pInput_data == nullptr)
    {
        // Handle memory allocation failure
        fprintf(stderr, "Failed to allocate memory for input data pointers\n");
        exit(EXIT_FAILURE);
    }

    *pOutput_data = (T **)calloc(model_info.num_output, sizeof(T *));
    if (*pOutput_data == nullptr)
    {
        // Handle memory allocation failure
        fprintf(stderr, "Failed to allocate memory for output data pointers\n");
        free(*pInput_data);
        exit(EXIT_FAILURE);
    }

    for (int i = 0; i < model_info.num_input; ++i)
    {
        int fm_size = model_info.input[i].w * model_info.input[i].h * model_info.input[i].c;
        (*pInput_data)[i] = (T *)calloc(fm_size, sizeof(T));
        if ((*pInput_data)[i] == nullptr)
        {
            // Handle memory allocation failure
            fprintf(stderr, "Failed to allocate memory for input featuremap %d\n", i);
            for (int j = 0; j < i; ++j)
            {
                free((*pInput_data)[j]);
            }
            free(*pInput_data);
            free(*pOutput_data);
            exit(EXIT_FAILURE);
        }
    }

    for (int i = 0; i < model_info.num_output; ++i)
    {
        int fm_size = model_info.output[i].w * model_info.output[i].h * model_info.output[i].c;
        (*pOutput_data)[i] = (T *)calloc(fm_size, sizeof(T));
        if ((*pOutput_data)[i] == nullptr)
        {
            // Handle memory allocation failure
            fprintf(stderr, "Failed to allocate memory for output featuremap %d\n", i);
            for (int j = 0; j < model_info.num_input; ++j)
            {
                free((*pInput_data)[j]);
            }
            free(*pInput_data);
            for (int j = 0; j < i; ++j)
            {
                free((*pOutput_data)[j]);
            }
            free(*pOutput_data);
            exit(EXIT_FAILURE);
        }
    }
}

// 獲取當前 CPU 負載信息
pair<long, long> get_cpu_times()
{
    ifstream stat_file("/proc/stat");
    string line;
    getline(stat_file, line);
    stat_file.close();

    vector<long> times;
    string cpu;
    long value;
    istringstream iss(line);
    iss >> cpu; // Skip "cpu" field
    while (iss >> value)
    {
        times.push_back(value);
    }

    long idle_time = times[3]; // idle time (4th field)
    long total_time = accumulate(times.begin(), times.end(), 0L);

    return {idle_time, total_time};
}

// 計算 CPU loading 的百分比
double calculate_cpu_load(pair<long, long> prev, pair<long, long> current)
{
    long idle_diff = current.first - prev.first;
    long total_diff = current.second - prev.second;
    return 100.0 * (1.0 - static_cast<double>(idle_diff) / total_diff);
}

void InfoWatcher(int monitoring_duration_seconds)
{
    if (monitoring_duration_seconds <= 0)
    {
        std::cerr << "Error: monitoring_duration_seconds must be greater than 0" << std::endl;
        return;
    }

    uint64_t prev_frame_count = g_frame_count;
    pair<long, long> prev_times = get_cpu_times();
    int idx_print = 0;
    int run_count = 0;
    unsigned int sleep_duration_ms = 100;
    int target_count = monitoring_duration_seconds * 1000 / sleep_duration_ms;
    while (g_is_running)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(sleep_duration_ms));
        run_count++;
        if (run_count == target_count)
        {
            {
                pair<long, long> current_times = get_cpu_times();
                double cpu_load = calculate_cpu_load(prev_times, current_times);
                prev_times = current_times;

                // FPS
                uint64_t diff_count = g_frame_count - prev_frame_count;
                prev_frame_count = g_frame_count;
                printf("%d: FPS %.1f | CPU_load %.1f %%\n", idx_print++, (float)diff_count / monitoring_duration_seconds, cpu_load);
            }
            run_count = 0;
        }
    }
    return;
}

float CalculateFPS(ChannelObject &channel)
{
    auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch()) -
                    channel.start_ms;
    float frames_per_second = static_cast<float>(kFpsCountMax) * 1000.0f / duration.count();
    channel.fps_number = frames_per_second;
    channel.frame_count = 0;
    return frames_per_second;
}

void RunSynchronizedInference(int idx)
{
    auto &chan_obj = g_chan_objs[idx];
    auto &input_source = chan_obj.input_source;
    auto &screen = chan_obj.screen;
    uint32_t disp_width = chan_obj.disp_width;
    uint32_t disp_height = chan_obj.disp_height;
    float fps_number = .0;
    float confidence;
    YOLOv8Result result;
    auto yolov8_handle = chan_obj.yolov8_handle.get();
    yolov8_handle->ComputePadding(disp_width, disp_height);

    int letterbox_width,letterbox_height;
    yolov8_handle->getLetterBoxDimension(letterbox_width, letterbox_height);

    cv::Mat letterbox_img = cv::Mat(letterbox_height, letterbox_width, CV_8UC3);

    InferenceType_e inf_type;

    while (g_is_running)
    {
        cv::Mat *disp_frame = screen->GetDisplayFrameBuf(idx);

        // Fill frame from input source
        // TODO: decouple the input and display resolution
        input_source->GetFrame2(*disp_frame, letterbox_img);

        inf_type = screen->GetInferenceType(idx);

        if (inf_type == SINGLE_INFERENCE_YOLOV8)
        {
            // preprocess
            uint16_t **bf16_input_data = g_input_data_buffer.pop();
            yolov8_handle->PreProcess2(letterbox_img.data, bf16_input_data);
            g_accl_input_queue.push(std::make_pair(bf16_input_data, idx));
            // postprocess
            uint16_t **bf16_output_data = g_accl_output_queues[idx].pop();
            if (bf16_output_data == nullptr)
                break;

            confidence = (screen->GetConfidenceValue() == -1.0) ? g_config.inf_confidence : screen->GetConfidenceValue();
            yolov8_handle->SetConfidenceThreshold(confidence);
            yolov8_handle->PostProcess(bf16_output_data, result);
            yolov8_handle->DrawResult(result, *disp_frame);
            yolov8_handle->ClearDetectionResults(result);
            g_output_data_buffer.push(bf16_output_data);
        }

        ++chan_obj.frame_count;
        ++g_frame_count;

        if (chan_obj.frame_count == 1)
        {
            chan_obj.start_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch());
        }
        else if (chan_obj.frame_count == (kFpsCountMax + 1))
        {
            fps_number = CalculateFPS(chan_obj);
        }

        screen->SetDisplayFrame(idx, disp_frame, fps_number);
    }

    goto leave;

leave:
    g_accl_input_queue.push({nullptr, -1});
}

void RunAsyncInferencePre(int idx)
{
    auto &chan_obj = g_chan_objs[idx];
    auto &input_source = chan_obj.input_source;
    auto &screen = chan_obj.screen;
    uint32_t disp_width = chan_obj.disp_width;
    uint32_t disp_height = chan_obj.disp_height;
    auto yolov8_handle = chan_obj.yolov8_handle.get();
    yolov8_handle->ComputePadding(disp_width, disp_height);

    int letterbox_width,letterbox_height;
    yolov8_handle->getLetterBoxDimension(letterbox_width, letterbox_height);

    cv::Mat letterbox_img = cv::Mat(letterbox_height, letterbox_width, CV_8UC3);

    InferenceType_e inf_type;

    while (g_is_running)
    {
        std::unique_lock<std::mutex> lock(chan_obj.mtx);
        chan_obj.cv_producer.wait(lock, [&]()
                                  { return chan_obj.disp_frames.size() < kMaxNumFramesInQueue || !g_is_running; });

        if (!g_is_running)
        {
            lock.unlock();
            break;
        }

        cv::Mat *disp_frame = screen->GetDisplayFrameBuf(idx);

        // Fill frame from input source
        // TODO: decouple the input and display resolution
        input_source->GetFrame2(*disp_frame, letterbox_img);
        chan_obj.disp_frames.push(disp_frame); // To be rendered in output callback function
        chan_obj.cv_consumer.notify_one();
        lock.unlock();

        inf_type = screen->GetInferenceType(idx);

        if (inf_type == SINGLE_INFERENCE_YOLOV8)
        {
            uint16_t **bf16_input_data = g_input_data_buffer.pop();

            yolov8_handle->PreProcess2(letterbox_img.data, bf16_input_data);

            g_accl_input_queue.push(std::make_pair(bf16_input_data, idx));
        }
    }

    g_accl_input_queue.push({NULL, -1});
    chan_obj.cv_consumer.notify_one();
}

void RunAsyncInferencePost(int idx)
{
    auto &chan_obj = g_chan_objs[idx];
    auto &screen = chan_obj.screen;
    auto yolov8_handle = chan_obj.yolov8_handle.get();
    YOLOv8Result result;
    float fps_number = .0;
    float confidence;

    cv::Mat *disp_frame;
    std::vector<uint16_t *> bf16_output_data;
    InferenceType_e inf_type;

    while (g_is_running)
    {
        inf_type = screen->GetInferenceType(idx);

        std::unique_lock<std::mutex> lock(chan_obj.mtx);
        chan_obj.cv_consumer.wait(lock, [&]()
                                  { return !chan_obj.disp_frames.empty() || !g_is_running; });

        if (!g_is_running)
        {
            lock.unlock();
            break;
        }

        disp_frame = chan_obj.disp_frames.front();
        chan_obj.disp_frames.pop();
        lock.unlock();
        chan_obj.cv_producer.notify_one();

        if (inf_type == SINGLE_INFERENCE_YOLOV8)
        {
            uint16_t **bf16_output_data = g_accl_output_queues[idx].pop();
            if (bf16_output_data == nullptr)
                break;
            confidence = (screen->GetConfidenceValue() == -1.0) ? g_config.inf_confidence : screen->GetConfidenceValue();
            yolov8_handle->SetConfidenceThreshold(confidence);
            yolov8_handle->PostProcess(bf16_output_data, result);
            yolov8_handle->DrawResult(result, *disp_frame);
            yolov8_handle->ClearDetectionResults(result);
            g_output_data_buffer.push(bf16_output_data);
        }
        else if (inf_type == NONE_INFERENCE)
        {
            while (!g_accl_output_queues[idx].empty())
                g_accl_output_queues[idx].pop();
        }

        ++chan_obj.frame_count;
        ++g_frame_count;

        if (chan_obj.frame_count == 1)
        {
            chan_obj.start_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch());
        }
        else if (chan_obj.frame_count == (kFpsCountMax + 1))
        {
            fps_number = CalculateFPS(chan_obj);
        }

        screen->SetDisplayFrame(idx, disp_frame, fps_number);
    }

    while (!chan_obj.disp_frames.empty())
        chan_obj.disp_frames.pop();
    chan_obj.cv_producer.notify_one();
}

void SendInferenceData()
{
    std::pair<uint16_t **, int> input;
    uint16_t **bf16_input_data;
    int channel_tag;
    int num_inputs = g_modelInfo.num_input;

    while (g_is_running)
    {
        input = g_accl_input_queue.pop();

        bf16_input_data = input.first;

        channel_tag = input.second;

        if (channel_tag == -1)
            break;

        g_inference_tags.push(channel_tag);

        for (int i = 0; i < num_inputs; i++)
        {
            memx_status status;

            status = memx_stream_ifmap(0, i, (void *)bf16_input_data[i], 0);

            // if ifmap is success set in ready to true until next set_data is called to copy data from user
            if (memx_status_error(status))
            {
                throw runtime_error("stream_ifmap failed, try resetting the MXA");
            }
        }

        g_input_data_buffer.push(bf16_input_data);
    }

    g_inference_tags.push(-1);
}

void ReceiveInferenceData()
{
    int channel_tag;
    int num_outputs = g_modelInfo.num_output;
    uint16_t **bf16_output_data;

    while (g_is_running || (g_inference_tags.size() > 0))
    {
        channel_tag = g_inference_tags.pop();

        if (channel_tag == -1)
            continue;

        bf16_output_data = g_output_data_buffer.pop();

        for (int i = 0; i < num_outputs; i++)
        {

            memx_status status;

            status = memx_stream_ofmap(0, i, (void *)bf16_output_data[i], 0);

            if (memx_status_error(status))
            {
                throw runtime_error("stream_ofmap failed, try resetting the MXA");
            }
        }

        g_accl_output_queues[channel_tag].push(bf16_output_data);
    }

    for (int i = 0; i < g_config.num_chs; i++)
        g_accl_output_queues[i].push(nullptr);
}

void clean()
{

    while (g_input_data_buffer.size() != 0)
    {
        uint16_t **input_data = g_input_data_buffer.pop();
        for (int i = 0; i < g_modelInfo.num_input; ++i)
        {
            if (input_data[i])
                free(input_data[i]);
        }
    }

    while (g_output_data_buffer.size() != 0)
    {
        uint16_t **output_data = g_output_data_buffer.pop();
        for (int i = 0; i < g_modelInfo.num_output; ++i)
        {
            if (output_data[i])
                free(output_data[i]);
        }
    }

    for (long unsigned int i = 0; i < g_input_sources.size(); i++)
    {
        if (g_input_sources.at(i))
            delete g_input_sources.at(i);
    }
}

#define MXM_GROUP_ID_0 0
#define MXM_MODEL_ID_0 0

void ParseArgs(int argc, char *argv[])
{
    int opt;
    string config_path;
    while ((opt = getopt(argc, argv, "c:d:h")) != -1)
    {
        switch (opt)
        {
        case 'c':
            config_path = string(optarg);
            ReadVmsConfigFromFile(config_path.c_str(), g_config);
            break;
        case 'd':
            g_duration_in_secs = std::stoi(optarg);
            break;
        case 'h':
        default:
            printf("-c: config file for the demo,\t\t\tdefault: %s\n", kDefaultConfigPath);
            printf("-d: duration to measure FPS and CPU loading,\tdefault: 5 seconds\n");
            exit(1);
            break;
        }
    }
    if (config_path.empty())
    {
        ReadVmsConfigFromFile(kDefaultConfigPath, g_config);
    }
    return;
}

int init_memx()
{
    memx_status status = MEMX_STATUS_OK;

    printf("line %d\n", __LINE__);

    status = memx_open(MXM_MODEL_ID_0, MXM_GROUP_ID_0, MEMX_DEVICE_CASCADE_PLUS); // create mpu interface
    if (status != MEMX_STATUS_OK)
    {
        printf("memx_open failed, error code = %d\n", status);
        return 0;
    }

    printf("memx_open = %d\n", status);

    uint32_t chips = 0;
    uint32_t mxm_cmd_d = 0;
    status = memx_operation(MXM_MODEL_ID_0, mxm_cmd_d, &chips, 0);
    if (status != MEMX_STATUS_OK)
    {
        printf("memx_operation failed, error code = %d\n", status);
        return 0;
    }

    printf("memx_operation = %d, chips = %d\n", status, chips);

    uint32_t dfp_num_chips = g_modelInfo.num_chips;

    switch (dfp_num_chips)
    {
    case 1:
        status = memx_config_mpu_group(MXM_GROUP_ID_0, MEMX_MPU_GROUP_CONFIG_ONE_GROUP_ONE_MPU);
        break;
    case 2:
        status = memx_config_mpu_group(MXM_GROUP_ID_0, MEMX_MPU_GROUP_CONFIG_ONE_GROUP_TWO_MPUS);
        break;
    case 3:
        status = memx_config_mpu_group(MXM_GROUP_ID_0, MEMX_MPU_GROUP_CONFIG_ONE_GROUP_THREE_MPUS);
        break;
    case 4:
        status = memx_config_mpu_group(MXM_GROUP_ID_0, MEMX_MPU_GROUP_CONFIG_ONE_GROUP_FOUR_MPUS);
        break;
    default:
        printf("error dfp_num_chips %d\n", dfp_num_chips);
        break;
    }

    if (status != MEMX_STATUS_OK)
    {
        printf("memx_config_mpu_group failed, error code = %d\n", status);
        return 0;
    }

    printf("memx_config_mpu_group = %d\n", status);

    // 3 input and output buffer set per channel
    status = memx_set_ifmap_queue_size(MXM_MODEL_ID_0, g_config.num_chs * 3);
    printf("memx_set_ifmap_queue_size = %d\n", status);

    status = memx_set_ofmap_queue_size(MXM_MODEL_ID_0, g_config.num_chs * 3);
    printf("memx_set_ofmap_queue_size = %d\n", status);

    status = memx_download_model(MXM_MODEL_ID_0, g_config.dfp_file.c_str(), 0,
                                 MEMX_DOWNLOAD_TYPE_WTMEM_AND_MODEL);
    if (status != MEMX_STATUS_OK)
    {
        printf("memx_download_model failed, error code = %d\n", status);
        return 0;
    }

    status = memx_set_stream_enable(MXM_MODEL_ID_0, 0);
    if (status != MEMX_STATUS_OK)
    {
        printf("memx_set_stream_enable failed, error code = %d\n", status);
        return 0;
    }

    return 0;
}

int main(int argc, char *argv[])
{
    // Handle SIGINT signal
    signal(SIGINT, signalHandler);
    ParseArgs(argc, argv);

    parse_mxm_dfp(g_config.dfp_file.c_str(), &g_modelInfo);

    init_memx();

    // Initialize GUI
    GuiView gui(argc, argv);
    g_gui = &gui;

    int screen_idx = g_config.screen_idx;
    auto screen = gui.screens.at(screen_idx).get();
    screen->SetSquareLayout(g_config.num_chs);           // Specify num_chs as 25 for a 5x5 square layout.
    screen->SetConfidenceValue(g_config.inf_confidence); // Add this if the demo needs to modify confidence at runtime
    screen->SetAllInferenceType(SINGLE_INFERENCE_YOLOV8);
    if (!g_config.model_name.empty())
        screen->SetModelName(g_config.model_name);

    

    // Get model information
    int model_id = 0;

    // Allocate input and output buffer pools
    for (int i = 0; i < kNumBuffersPerChannel * g_config.num_chs; i++)
    {
        uint16_t **input_data;
        uint16_t **output_data;
        allocate_memory_model_input_output(g_modelInfo, &input_data, &output_data);
        g_input_data_buffer.push(input_data);
        g_output_data_buffer.push(output_data);
    }

    int model_input_height = g_modelInfo.input[0].h;
    int model_input_width = g_modelInfo.input[0].w;
    int model_input_channel = g_modelInfo.input[0].c;

    // Initialize input input_sources
    InitCaps(screen, g_config, g_input_sources, model_input_height);

    vector<std::thread> threads;
    std::thread send_thread = std::thread(SendInferenceData);
    std::thread recv_thread = std::thread(ReceiveInferenceData);
    for (uint32_t idx = 0; idx < screen->NumViewers(); idx++)
    {
        g_chan_objs[idx].screen = screen;
        g_chan_objs[idx].disp_width = screen->GetViewerWidth(idx);
        g_chan_objs[idx].disp_height = screen->GetViewerHeight(idx);
        g_chan_objs[idx].frame_count = 0;
        g_chan_objs[idx].input_source = g_input_sources.at(idx);
        g_chan_objs[idx].yolov8_handle = std::make_unique<YOLOv8>(
            model_input_width, model_input_height, model_input_channel,
            g_config.inf_confidence, g_config.inf_iou);
#ifdef ASYNC_INFERENCE
        threads.push_back(std::thread(RunAsyncInferencePre, idx));
        threads.push_back(std::thread(RunAsyncInferencePost, idx));
#else
        threads.push_back(std::thread(RunSynchronizedInference, idx));
#endif

		std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    threads.emplace_back(InfoWatcher, g_duration_in_secs);

    // Run GUI, this will block the main thread until the exit button is pressed
    printf("press exit button (at top right) or ctrl-c to exit\n");
    screen->Show();
    gui.Run();

    g_is_running = false;

    for (auto &thread : threads)
        thread.join();

    send_thread.join();
    recv_thread.join();

    clean();

    printf("Exit sucessfully.\n");

    return 0;
}
