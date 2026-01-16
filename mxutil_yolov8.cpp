#include "mxutil_yolov8.h"

YOLOv8::YOLOv8(size_t input_width, size_t input_height, size_t input_channel,
               float confidence_thresh, float iou_thresh)
{
    Init(input_width, input_height, input_channel,
         confidence_thresh, iou_thresh,
         COCO_CLASS_NUMBER, COCO_NAMES);
}

YOLOv8::YOLOv8(size_t input_width, size_t input_height, size_t input_channel,
               float confidence_thresh, float iou_thresh, size_t class_count, const char **class_labels)
{
    Init(input_width, input_height, input_channel,
         confidence_thresh, iou_thresh,
         class_count, class_labels);
}

void YOLOv8::Init(size_t accl_input_width, size_t accl_input_height, size_t accl_input_channel,
                  float confidence_thresh, float iou_thresh, size_t class_count, const char **class_labels)
{
    if (confidence_thresh < 0.0f || confidence_thresh > 1.0f || iou_thresh < 0.0f || iou_thresh > 1.0f)
    {
        throw std::invalid_argument("Confidence and IOU threshold must be between 0.0 and 1.0.");
    }

    if (accl_input_width != accl_input_height)
    {
        throw std::invalid_argument("The YOLOv8 api requires model input to have equal width and height dimensions."
                                    "Currently, inconsistent input dimensions are not supported.");
    }

    accl_input_width_ = accl_input_width;
    accl_input_height_ = accl_input_height;
    accl_input_channel_ = accl_input_channel;
    confidence_thresh_ = confidence_thresh;
    iou_thresh_ = iou_thresh;
    class_labels_ = class_labels;
    class_count_ = class_count;
    int color_size = COCO_TEXT_COLORS.size();
    valid_input_ = false;

    // set label and bbox color
    for (size_t i = 0; i < class_count_; i++)
    {
        cv::Scalar label_color = COCO_TEXT_COLORS[i % color_size];
        cv::Scalar bbox_color = COCO_BOX_COLORS[i % color_size];
        class_label_colors_.push_back(label_color);
        bounding_box_colors_.push_back(bbox_color);
    }

    yolo_post_layers_[0] =
        {
            .coordinate_ofmap_flow_id = 0,
            .confidence_ofmap_flow_id = 1,
            .width = accl_input_width_ / 8,   // L0_HW, 640 / 8 = 80
            .height = accl_input_height_ / 8, // L0_HW, 640 / 8 = 80
            .ratio = 8,
            .coordinate_fmap_size = 64,
        };

    yolo_post_layers_[1] =
        {
            .coordinate_ofmap_flow_id = 2,
            .confidence_ofmap_flow_id = 3,
            .width = accl_input_width_ / 16,   // L1_HW, 640 / 16 = 40
            .height = accl_input_height_ / 16, // L1_HW, 640 / 16 = 40
            .ratio = 16,
            .coordinate_fmap_size = 64,
        };

    yolo_post_layers_[2] =
        {
            .coordinate_ofmap_flow_id = 4,
            .confidence_ofmap_flow_id = 5,
            .width = accl_input_width_ / 32,   // L2_HW, 640 / 32 = 20
            .height = accl_input_height_ / 32, // L2_HW, 640 / 32 = 20
            .ratio = 32,
            .coordinate_fmap_size = 64,
        };
}

YOLOv8::~YOLOv8()
{
}

float YOLOv8::GetConfidenceThreshold()
{
    std::lock_guard<std::mutex> guard(confidence_mutex_);
    return confidence_thresh_;
}

void YOLOv8::SetConfidenceThreshold(float confidence)
{
    if (confidence < 0.0f || confidence > 1.0f)
    {
        throw std::invalid_argument("Confidence threshold must be between 0.0 and 1.0.");
    }

    std::lock_guard<std::mutex> guard(confidence_mutex_);
    confidence_thresh_ = confidence;
}

bool YOLOv8::IsHorizontalInput(int disp_width, int disp_height)
{
    if (disp_height > disp_width)
    {
        printf("Invalid display image: only horizontal images are supported.\n");
        return false;
    }
    return true;
}

void YOLOv8::ComputePadding(int disp_width, int disp_height)
{
    if (!IsHorizontalInput(disp_width, disp_height))
        return;

    //  accl_input_height_ is equal to accl_input_width_
    letterbox_ratio_ = (float)accl_input_height_ / mxutil_max(disp_width, disp_height);

    letterbox_width_ = disp_width * letterbox_ratio_;
    letterbox_height_ = disp_height * letterbox_ratio_;

    padding_width_ = (accl_input_width_ - letterbox_width_) / 2;
    padding_height_ = (accl_input_height_ - letterbox_height_) / 2;

    valid_input_ = true;
}

void YOLOv8::getLetterBoxDimension(int &letterbox_width, int &letterbox_height)
{
    letterbox_width = letterbox_width_;
    letterbox_height = letterbox_height_;
}

void RGB888ToBF16(uint8_t *input_rgb, uint16_t *output_bf16, int num_values)
{
    for (int i = 0; i < num_values; i++)
    {
        float normalized_value = input_rgb[i] / 255.0f;

        uint32_t float_bits = *((uint32_t *)&normalized_value);
        uint16_t bf16_bits = float_bits >> 16;

        output_bf16[i] = bf16_bits;
    }
}

void YOLOv8::PreProcess(uint8_t *rgb_data, int image_width, int image_height, uint16_t *input_buffers[])
{
    if (!valid_input_)
    {
        throw std::runtime_error("Make sure to call ComputePadding() before further processing.");
    }

    constexpr int kNumChannels = 3;
    cv::Mat src_img = cv::Mat(image_height, image_width, CV_8UC3, rgb_data);
    cv::Mat resized_img;
    cv::resize(src_img, resized_img, cv::Size(letterbox_width_, letterbox_height_), 0, 0, cv::INTER_LINEAR);

    int offset = padding_height_ * accl_input_width_ * kNumChannels;
    uint16_t *buffer_ptr = input_buffers[0] + offset;                               // YOLOv8 has 1 input
    RGB888ToBF16(resized_img.data, buffer_ptr, resized_img.total() * kNumChannels); // YOLOv8 has 1 input
}

void YOLOv8::PreProcess2(uint8_t *letterbox_rgb_data, uint16_t *input_buffers[])
{
    if (!valid_input_)
    {
        throw std::runtime_error("Make sure to call ComputePadding() before further processing.");
    }

    int offset = padding_height_ * accl_input_width_ * 3;
    uint16_t *buffer_ptr = input_buffers[0] + offset;                               // YOLOv8 has 1 input
    RGB888ToBF16(letterbox_rgb_data, buffer_ptr, letterbox_width_*letterbox_height_* 3); // YOLOv8 has 1 input
}

void YOLOv8::ClearDetectionResults(YOLOv8Result &result)
{
    while (!result.bboxes.empty())
        result.bboxes.pop();
}

void YOLOv8::DrawResult(YOLOv8Result &result, cv::Mat &image)
{
    static int y_min, x_min, y_max, x_max, class_index;
    float class_score;
    std::queue<BBox> bboxes = result.bboxes;

    while (!bboxes.empty())
    {
        BBox bbox = bboxes.front();
        bboxes.pop();

        class_index = bbox.class_index;
        class_score = bbox.class_score;

        x_min = static_cast<int>((bbox.x_min - padding_width_) / letterbox_ratio_);
        y_min = static_cast<int>((bbox.y_min - padding_height_) / letterbox_ratio_);
        x_max = static_cast<int>((bbox.x_max - padding_width_) / letterbox_ratio_);
        y_max = static_cast<int>((bbox.y_max - padding_height_) / letterbox_ratio_);

        _draw_bbox(image, x_min, y_min, x_max, y_max,
                   bounding_box_colors_[class_index],
                   class_label_colors_[class_index],
                   class_labels_[class_index], class_score);
    }

    return;
}

void YOLOv8::GetDetection(std::queue<BBox> &bboxes, int layer_id, float *confidence_cell_buf,
                          float *coordinate_cell_buf, int row, int col)
{
    // process confidence score
    float best_label_score = -1.0;
    int best_label;

    for (size_t label = 0; label < class_count_; label++)
    {
        float conf = mxutil_prepost_sigmoid(confidence_cell_buf[label]);

        if (conf > best_label_score)
        {
            best_label_score = conf;
            best_label = label;
        }
    }

    if (best_label_score < confidence_thresh_)
        return;

    std::vector<float> feature_value{};

    for (int channel = 0; channel < 4; channel++)
    { // split 64 into 4*16
        float value = 0.0;
        float *feature_buf = coordinate_cell_buf + channel * 16;
        float softmax_sum = 0.0;
        float local_max = feature_buf[0];

        // apply softmax and weighted sum
        for (int i = 1; i < 16; i++)
        {
            if (feature_buf[i] > local_max)
                local_max = feature_buf[i];
        }

        for (int i = 0; i < 16; i++)
        {
            softmax_sum += expf(feature_buf[i] - local_max);
        }
        for (int i = 0; i < 16; i++)
        {
            value += ((float)i * (float)(expf(feature_buf[i] - local_max) / softmax_sum));
        }
        feature_value.push_back(value);
    }

    float center_x, center_y, w, h;

    center_x = (feature_value[2] - feature_value[0] + 2 * (0.5 + ((float)col))) * 0.5 * yolo_post_layers_[layer_id].ratio;
    center_y = (feature_value[3] - feature_value[1] + 2 * (0.5 + ((float)row))) * 0.5 * yolo_post_layers_[layer_id].ratio;
    w = (feature_value[2] + feature_value[0]) * yolo_post_layers_[layer_id].ratio;
    h = (feature_value[3] + feature_value[1]) * yolo_post_layers_[layer_id].ratio;

    // printf("[Layer%d] (%0.3f) %s\t: %.2f\t,%.2f\t,%.2f\t,%.2f\t]\n", layer_id, best_label_score, class_labels_[best_label], center_x, center_y, w, h);

    float min_x = mxutil_max(center_x - 0.5 * w, .0);
    float min_y = mxutil_max(center_y - 0.5 * h, .0);
    float max_x = mxutil_min(center_x + 0.5 * w, accl_input_width_);
    float max_y = mxutil_min(center_y + 0.5 * h, accl_input_height_);

    BBox bbox(best_label, best_label_score, min_x, min_y, max_x, max_y);

    non_maximum_suppression(bboxes, bbox, iou_thresh_);
}

void YOLOv8::PostProcess(std::vector<float *> output_buffers, YOLOv8Result &result)
{
    if (!valid_input_)
    {
        throw std::runtime_error("Make sure to call ComputePadding() before further processing.");
    }

    if (output_buffers.empty())
    {
        throw std::invalid_argument("output_buffers cannot be null.");
    }

    for (size_t layer_id = 0; layer_id < kNumPostProcessLayers; ++layer_id)
    {
        const auto &layer = yolo_post_layers_[layer_id];
        const int confidence_floats_per_row = (layer.width * class_count_);               // 80 x 80
        const int coordinate_floats_per_row = (layer.width * layer.coordinate_fmap_size); // 80 x 64

        const int conf_id = layer.confidence_ofmap_flow_id;
        const int coord_id = layer.coordinate_ofmap_flow_id;

        float *confidence_base = output_buffers[conf_id];
        float *coordinate_base = output_buffers[coord_id];

        if (!confidence_base || !coordinate_base)
        {
            throw std::invalid_argument("One or more output buffers are null.");
        }

        for (size_t row = 0; row < layer.height; row++)
        {
            float *confidence_row_buf = confidence_base + row * confidence_floats_per_row;
            float *coordinate_row_buf = coordinate_base + row * coordinate_floats_per_row;

            for (size_t col = 0; col < layer.width; col++)
            {
                float *confidence_cell_buf = confidence_row_buf + col * class_count_;
                float *coordinate_cell_buf = coordinate_row_buf + col * layer.coordinate_fmap_size;
                GetDetection(result.bboxes, layer_id, confidence_cell_buf, coordinate_cell_buf, row, col);
            }
        }
    }
}

void YOLOv8::CalculateBboxParams(const float *feature_values, int layer_id, int row, int col,
                                 float &center_x, float &center_y, float &box_width, float &box_height)
{
    const float ratio = yolo_post_layers_[layer_id].ratio;

    center_x = (feature_values[2] - feature_values[0] + 2.0f * (0.5f + static_cast<float>(col))) * 0.5f * ratio;
    center_y = (feature_values[3] - feature_values[1] + 2.0f * (0.5f + static_cast<float>(row))) * 0.5f * ratio;
    box_width = (feature_values[2] + feature_values[0]) * ratio;
    box_height = (feature_values[3] + feature_values[1]) * ratio;
}

void YOLOv8::GetFeatureValues(const float *coordinate_buffer, float *feature_values)
{
    constexpr int kNumChannels = 4;
    constexpr int kChannelSize = 16;

    for (int channel = 0; channel < kNumChannels; ++channel)
    {
        const float *feature_buf = coordinate_buffer + channel * kChannelSize;
        float local_max = feature_buf[0];

        // Find local max
        for (int i = 1; i < kChannelSize; ++i)
        {
            if (feature_buf[i] > local_max)
            {
                local_max = feature_buf[i];
            }
        }

        // Compute softmax and weighted sum in a single pass
        float softmax_sum = 0.0f;
        float value = 0.0f;
        float temp[kChannelSize];
        for (int i = 0; i < kChannelSize; ++i)
        {
            temp[i] = feature_buf[i] - local_max;
            float exp_val = expf(temp[i]);
            softmax_sum += exp_val;
            value += static_cast<float>(i) * exp_val;
        }
        feature_values[channel] = value / softmax_sum;
    }
}

std::pair<int, float> YOLOv8::GetBestLabelAndScore(const uint16_t *confidence_buffer_bf16)
{
    float best_label_score = -1.0f;
    int best_label = -1;

    for (size_t label = 0; label < class_count_; label++)
    {
        uint32_t int_rep = static_cast<uint32_t>(confidence_buffer_bf16[label]) << 16;
        float confidence = *reinterpret_cast<float *>(&int_rep);
        confidence = mxutil_prepost_sigmoid(confidence);

        if (confidence > best_label_score)
        {
            best_label_score = confidence;
            best_label = static_cast<int>(label);
        }
    }

    return {best_label, best_label_score};
}

void YOLOv8::GetDetection(std::queue<BBox> &bboxes, int layer_id, const uint16_t *confidence_buffer_bf16,
                          const uint16_t *coordinate_buffer_bf16, int row, int col)
{
    // Process confidence score
    float best_label_score = -1.0f;
    int best_label = -1;

    // Extract the best label and confidence score
    auto best_label_score_pair = GetBestLabelAndScore(confidence_buffer_bf16);
    best_label = best_label_score_pair.first;
    best_label_score = best_label_score_pair.second;

    if (best_label_score < confidence_thresh_)
    {
        return;
    }

    // Convert coordinate data from BF16 to FP32
    int fmap_size = yolo_post_layers_[layer_id].coordinate_fmap_size; // 64
    float coordinate_buffer_fp32[fmap_size];
    BF16ToFP32(coordinate_buffer_bf16, coordinate_buffer_fp32, fmap_size);

    // Get feature values by applying softmax and weighted sum on each channel
    float feature_values[4];
    GetFeatureValues(coordinate_buffer_fp32, feature_values);

    // Calculate bounding box parameters
    float center_x, center_y, width, height;
    CalculateBboxParams(feature_values, layer_id, row, col, center_x, center_y, width, height);

    float min_x = mxutil_max(center_x - 0.5f * width, 0.0f);
    float min_y = mxutil_max(center_y - 0.5f * height, 0.0f);
    float max_x = mxutil_min(center_x + 0.5f * width, static_cast<float>(accl_input_width_));
    float max_y = mxutil_min(center_y + 0.5f * height, static_cast<float>(accl_input_height_));

    // Add bounding box after applying NMS
    BBox bbox(best_label, best_label_score, min_x, min_y, max_x, max_y);
    non_maximum_suppression(bboxes, bbox, iou_thresh_);
}

void YOLOv8::PostProcess(uint16_t *output_buffers[], YOLOv8Result &result)
{
    if (!valid_input_)
    {
        throw std::runtime_error("Make sure to call ComputePadding() before further processing.");
    }

    if (!output_buffers)
    {
        throw std::invalid_argument("output_buffers cannot be null.");
    }

    for (size_t layer_id = 0; layer_id < kNumPostProcessLayers; ++layer_id)
    {
        const auto &layer = yolo_post_layers_[layer_id];
        const int confidence_floats_per_row = layer.width * class_count_;
        const int coordinate_floats_per_row = layer.width * layer.coordinate_fmap_size;

        const int conf_id = layer.confidence_ofmap_flow_id;
        const int coord_id = layer.coordinate_ofmap_flow_id;

        const uint16_t *confidence_base = output_buffers[conf_id];
        const uint16_t *coordinate_base = output_buffers[coord_id];

        if (!confidence_base || !coordinate_base)
        {
            throw std::invalid_argument("One or more output buffers are null.");
        }

        for (size_t row = 0; row < layer.height; ++row)
        {
            const uint16_t *confidence_row_buf = confidence_base + row * confidence_floats_per_row;
            const uint16_t *coordinate_row_buf = coordinate_base + row * coordinate_floats_per_row;

            for (size_t col = 0; col < layer.width; ++col)
            {
                // Calculate the starting address for confidence and coordinate values for each cell
                const uint16_t *confidence_cell_buf = confidence_row_buf + col * class_count_;
                const uint16_t *coordinate_cell_buf = coordinate_row_buf + col * layer.coordinate_fmap_size;
                GetDetection(result.bboxes, layer_id, confidence_cell_buf, coordinate_cell_buf, row, col);
            }
        }
    }
}
