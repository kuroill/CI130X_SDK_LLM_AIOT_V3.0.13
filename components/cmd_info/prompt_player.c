/**
 * @file prompt_player.c
 * @brief 
 * @version 0.1
 * @date 2019-04-30
 * 
 * @copyright Copyright (c) 2019 Chipintelli Technology Co., Ltd.
 * 
 */

#include <stdio.h>
#include "command_file_reader.h"
#include "command_info.h"
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "semphr.h"
#include "ci_log.h"
#include "prompt_player.h"
#include "codec_manager.h"
#include "status_share.h"
#include "ci_flash_data_info.h"
#include "asr_api.h"
#include "timers.h"
#include "cias_aiot_protocol.h"
#include "user_config.h"
#if SIMPLE_AUDIO_PLAYER_ENABLE
#include "simple_audio_player.h"
#else
#include "audio_play_api.h"
#endif
typedef struct voice_play_info_st
{
    cmd_handle_t cmd_handle;
    uint16_t start_index;
    uint16_t end_index;
    int select_index;                           //!选择播报索引, >=0:指定的选择索引号;-1:交由系统选择;-2:指定为voice_id播报
    play_done_callback_t play_done_callback;    //!播放结束的回调函数;
}voice_play_info_t;

typedef struct prompt_player_st
{
    FunctionalState enabled_flag;               //!提示音播报是否使能
    QueueHandle_t play_queue;                   //!播放队列
    SemaphoreHandle_t semaphore;    
    bool mute_voice_in_flag;                    //!语音输入mute标志
    uint8_t combination_number;
    uint8_t combination_index;
    uint8_t pause_asr_count;
    #if USE_AEC_MODULE
    TimerHandle_t timer_handle;
    #endif
    
    uint32_t combination_list[MAX_COMBINATION_COUNT];
#if SIMPLE_AUDIO_PLAYER_ENABLE
    uint8_t combination_gain_ratios[MAX_COMBINATION_COUNT];
#endif
}prompt_player_t;


static prompt_player_t prompt_player = 
{
    ENABLE,     //enabled_flag
    0,          //play_queue
    NULL,       //semaphore
    false,      //mute_voice_in_flag
    0,          //combination_number
    0,          //combination_index    
    0,          //pause_asr_count
    #if USE_AEC_MODULE
    0,          //timer_handle
    #endif
};


/**
 * @brief Get the mute voice in state object, DENOISE will used this function
 *
 * @return true mute voice in, data is 0
 * @return false voice in is normal
 */
bool get_mute_voice_in_state( void )
{
    return prompt_player.mute_voice_in_flag;
}
//检查是否是组合播报,并且后续有播报词
bool check_combination_index_state(void)
{
    if (prompt_player.combination_index < prompt_player.combination_number)
    return true;
    else
    return false;
}
__attribute__((weak)) void prompt_on_voice_id_played(uint16_t voice_id)
{
    (void)voice_id;
}

static void combination_callback(int32_t play_cb_state);

static void pop_from_play_queue()
{
    voice_play_info_t voice_play_info;
    BaseType_t rst = xQueueReceive(prompt_player.play_queue, &voice_play_info, 0);
    if (pdTRUE == rst)
    {
        resume_asr();
        if (voice_play_info.play_done_callback)
        {
            voice_play_info.play_done_callback(voice_play_info.cmd_handle);
        }
    }
}

static void clean_play_queue()
{
    voice_play_info_t voice_play_info;
    while (pdTRUE == xQueueReceive(prompt_player.play_queue, &voice_play_info, 0))
    {
        resume_asr();
        if (voice_play_info.play_done_callback)
        {
            voice_play_info.play_done_callback(voice_play_info.cmd_handle);
        }
    }
    #if SIMPLE_AUDIO_PLAYER_ENABLE
    /* The ESP downlink may own the PA when a prompt is stopped or rejected. */
    audio_play_idle_pa_off(PLAYER_CONTROL_PA != 0);
    #elif (PLAYER_CONTROL_PA)
    audio_play_hw_pa_da_ctl(DISABLE,true);
    mprintf("pa_off\r\n");
    #else
    audio_play_hw_pa_da_ctl(DISABLE,false);
    #endif
    prompt_player.combination_number = 0;
    prompt_player.combination_index = 0;
}


#if SIMPLE_AUDIO_PLAYER_ENABLE
static uint8_t prompt_gain_ratio_percent(uint16_t voice_id)
{
#ifdef WAKEUP_DING_VOICE_ID
    if(voice_id == WAKEUP_DING_VOICE_ID)
    {
        return WAKEUP_DING_GAIN_RATIO_PERCENT;
    }
#endif
    return SAP_DEFAULT_PROMPT_GAIN_RATIO_PERCENT;
}

static void prompt_play_next_combination(void)
{
    uint8_t index = prompt_player.combination_index++;
    sap_play(prompt_player.combination_list[index], combination_callback,
        prompt_player.combination_gain_ratios[index]);
}
#endif

static int prompt_play_inner(voice_play_info_t *p_voice_play_info, bool from_callback)
{
    uint16_t voice_id_buffer[MAX_COMBINATION_COUNT];
    int32_t combination_number;
    if (p_voice_play_info->select_index == -2)  // 是否为voice ID播报
    {
        combination_number = 1;
        voice_id_buffer[0] = (uint16_t)(p_voice_play_info->cmd_handle);
    }
    else
    {
        combination_number = cmd_info_get_voice_index(
                                p_voice_play_info->start_index,
                                p_voice_play_info->end_index, 
                                p_voice_play_info->select_index, 
                                voice_id_buffer, 
                                MAX_COMBINATION_COUNT);
    }
    
    if (combination_number <= 0)
    {
        pop_from_play_queue();
        return 1;
    }
    else
    {
        if (combination_number <= MAX_COMBINATION_COUNT)
        {
            if(get_voice_addr_by_id(voice_id_buffer, prompt_player.combination_list, combination_number) != 0)
            {
                pop_from_play_queue();
                return 1;
            }
#if SIMPLE_AUDIO_PLAYER_ENABLE
            for(int i = 0; i < combination_number; i++)
            {
                prompt_player.combination_gain_ratios[i] = prompt_gain_ratio_percent(voice_id_buffer[i]);
            }
#endif
            prompt_player.combination_number = combination_number;
            prompt_player.combination_index = 0;

			#if SIMPLE_AUDIO_PLAYER_ENABLE
			prompt_play_next_combination();
			#else
            pause_audio_play_prompt(prompt_player.combination_list[prompt_player.combination_index++], 1, combination_callback);
			#endif
        }
        else
        {
            ci_logerr(CI_LOG_ERROR,"too many combination voice\n");
            clean_play_queue();
        }
    }
    return 0;
}
static void combination_callback(int32_t play_cb_state)
{
    voice_play_info_t voice_play_info;
#if SIMPLE_AUDIO_PLAYER_ENABLE
    bool voice_id_completed = false;
    uint16_t completed_id = 0;
#endif
    
    if (prompt_player.semaphore)
    {
        xSemaphoreTake(prompt_player.semaphore, portMAX_DELAY);
    }

#if !SIMPLE_AUDIO_PLAYER_ENABLE
    if (AUDIO_PLAY_CB_STATE_PLAY_THRESHOLD == play_cb_state &&
        (prompt_player.combination_index >= prompt_player.combination_number))
    {
        if (prompt_player.semaphore)
        {
            xSemaphoreGive(prompt_player.semaphore);
        }
        return;
    }
#endif
    if ((prompt_player.combination_index >= prompt_player.combination_number) 
            || (play_cb_state < 0)
#if !SIMPLE_AUDIO_PLAYER_ENABLE
            || (AUDIO_PLAY_CB_STATE_PAUSE_BEFORE_THRESHOLD == play_cb_state)
            || (AUDIO_PLAY_CB_STATE_PAUSE_AFTER_THRESHOLD == play_cb_state)
#endif
        )
    {
        //调用上一个播报音的结束回调
        BaseType_t rst = xQueueReceive(prompt_player.play_queue, &voice_play_info, 0);
        if (pdTRUE == rst)
        {
#if SIMPLE_AUDIO_PLAYER_ENABLE
            if (play_cb_state == 0 && voice_play_info.select_index == -2 && sap_flash_prompt_completed())
            {
                voice_id_completed = true;
                completed_id = (uint16_t)(uintptr_t)voice_play_info.cmd_handle;
            }
#endif
            resume_asr();
            if (voice_play_info.play_done_callback)     
            {                
                voice_play_info.play_done_callback(voice_play_info.cmd_handle);
            }
        }
        
        //播放下一个顺序播报音
        rst = xQueuePeek(prompt_player.play_queue, &voice_play_info, 0);
#if SIMPLE_AUDIO_PLAYER_ENABLE       
        if (pdTRUE == rst && (play_cb_state == 0))
#else
        if (pdTRUE == rst && (play_cb_state == AUDIO_PLAY_CB_STATE_DONE))
#endif
        {
            if (prompt_play_inner(&voice_play_info, true) != 0)
            {
                clean_play_queue();
            }
        }        
        else
        {
            clean_play_queue();
        }
    }
#if SIMPLE_AUDIO_PLAYER_ENABLE   
    else if (prompt_player.combination_index < prompt_player.combination_number && play_cb_state == 0)
#else
    else if (prompt_player.combination_index < prompt_player.combination_number && play_cb_state == AUDIO_PLAY_CB_STATE_DONE)
#endif
    {
		//播放下一个组合播报音
		#if SIMPLE_AUDIO_PLAYER_ENABLE
		prompt_play_next_combination();
		#else
		pause_audio_play_prompt(prompt_player.combination_list[prompt_player.combination_index++], 1, combination_callback);
		#endif
    }

    if (prompt_player.semaphore)
    {
        xSemaphoreGive(prompt_player.semaphore);
    }
#if SIMPLE_AUDIO_PLAYER_ENABLE
    if (voice_id_completed)
    {
        prompt_on_voice_id_played(completed_id);
    }
#endif
}


static uint32_t voice_play_info_add_to_queue(voice_play_info_t *p_voice_play_info)
{
    if (errQUEUE_FULL == xQueueSend(prompt_player.play_queue,p_voice_play_info, 0))
    {
        ci_logerr(LOG_CMD_INFO, "prompt queue full\n");
        return 1;
    }
    return 0;
}

void prompt_player_enable(FunctionalState state)
{
#if PROMPT_CLOSE_EN
    prompt_player.enabled_flag = state;
#endif
}

extern CiasAiotFuncParamTypedef gCiasAiotFuncParam;
uint32_t prompt_play_by_cmd_handle(
    cmd_handle_t cmd_handle,
    int select_index,
    play_done_callback_t play_done_callback,
    bool preemptive)
{
#if !AUDIO_PLAYER_ENABLE && !NET_AUDIO_PLAY_BY_OPUS
    if (play_done_callback)
    {
        cmd_handle = (select_index == -2) ? NULL : cmd_handle;
        play_done_callback(cmd_handle);
    }
    return 0;
#endif
    uint32_t ret = 1;

    if (prompt_player.semaphore == NULL)
    {
        prompt_player.semaphore = xSemaphoreCreateMutex();
    }
    if (prompt_player.semaphore)
    {
        xSemaphoreTake(prompt_player.semaphore, portMAX_DELAY);
    }

    if (!prompt_player.play_queue)
    {
        prompt_player.play_queue = xQueueCreate(5, sizeof(voice_play_info_t));
        if (!prompt_player.play_queue)
        {
            ci_logerr(LOG_CMD_INFO, "not enough memory\n");
        }
    }

    if (!prompt_player.enabled_flag)
    {
        cmd_handle = cmd_info_find_command_by_string("<beep>");
        select_index = -1;
    }

    voice_play_info_t voice_play_info;
    voice_play_info.cmd_handle = cmd_handle;
    voice_play_info.play_done_callback = play_done_callback;
    voice_play_info.select_index = select_index;
    if (select_index == -2)
    {
        voice_play_info.start_index = 1;
        voice_play_info.end_index = 0;
    }
    else
    {
        cmd_info_get_voice_index_from_handle(cmd_handle, &(voice_play_info.start_index), &(voice_play_info.end_index));
    }

    if ((!is_valid_cmd_handle(cmd_handle) && (select_index != -2)) || !prompt_player.play_queue)
    {
        if (play_done_callback)
        {
            play_done_callback(cmd_handle);
        }
        if (prompt_player.semaphore)
        {
            xSemaphoreGive(prompt_player.semaphore);
        }
        return ret;
    }
#if NET_AUDIO_PLAY_BY_OPUS && !SIMPLE_AUDIO_PLAYER_ENABLE
    if(get_audio_play_state() == AUDIO_PLAY_STATE_PLAYING && preemptive)
#else
    if (prompt_player.combination_number > 0 && preemptive)     //当前是否正在播报,需要打断
#endif
    {
#if NET_AUDIO_PLAY_BY_OPUS && !SIMPLE_AUDIO_PLAYER_ENABLE
        set_audio_play_state(AUDIO_PLAY_STATE_STOP);
        int timeout = 2000;        //2秒
        while((get_audio_play_state() != AUDIO_PLAY_STATE_IDLE)  && (timeout > 0))
        {
            vTaskDelay(1);
            timeout--;
        }
#else
#if SIMPLE_AUDIO_PLAYER_ENABLE
        sap_stop();
#else
        pause_play(NULL,NULL);
#endif
        int timeout = 2000;        //2秒
        if (prompt_player.semaphore)
        {
            xSemaphoreGive(prompt_player.semaphore);
        }
        #if SIMPLE_AUDIO_PLAYER_ENABLE
        int cnt = 0; 
        while(prompt_player.combination_number > 0 && timeout > 0)
        {
            cnt++;
			if(cnt % 20 == 0)
            {
                sap_stop();
            }
            vTaskDelay(pdMS_TO_TICKS(2));
            timeout--;
        }
        #else
        while(prompt_player.combination_number > 0 && timeout > 0)
        {
			pause_play(NULL,NULL);
            vTaskDelay(1);
            timeout--;
        }
        #endif
        if (prompt_player.semaphore)
        {
            xSemaphoreTake(prompt_player.semaphore, portMAX_DELAY);
        }  
#endif
    }    
    ret = voice_play_info_add_to_queue(&voice_play_info);
    if (ret != 0)
    {
        if (voice_play_info.play_done_callback)
        {
            cmd_handle = (select_index == -2) ? NULL : cmd_handle;
            voice_play_info.play_done_callback(cmd_handle);
        }
    }
    else
    {
        #if ONE_SHOT_ENABLE
        uint32_t rst = cmd_info_is_wakeup_word(cmd_handle);
        pause_asr(!rst, !rst);
        #elif USE_AEC_MODULE
        if(CI_SS_CWSL_AEC_MUTE_ON == ciss_get(CI_SS_CWSL_AEC_MUTE_STATE))
        {
            pause_asr(1, 1);
        }
        else
        {
            pause_asr(0, 0);
        }
        #else
        pause_asr(1, 1);
        #endif
        if (preemptive || prompt_player.combination_number <= 0)
        {
            if(prompt_play_inner(&voice_play_info, false) != 0)
			{
                resume_asr();
            }
        }
        ret = 0;
    }
    
    if (prompt_player.semaphore)
    {
        xSemaphoreGive(prompt_player.semaphore);
    }
    return ret;
}

//针对离在线通过指令进入唤醒状态的回调处理
uint32_t prompt_play_by_cmd_handle_v1(
    cmd_handle_t cmd_handle,
    int select_index,
    play_done_callback_t play_done_callback,
    bool preemptive)
{
#if !AUDIO_PLAYER_ENABLE && !NET_AUDIO_PLAY_BY_OPUS
    if (play_done_callback)
    {
        cmd_handle = (select_index == -2) ? NULL : cmd_handle;
        play_done_callback(cmd_handle);
    }
    return 0;
#endif
    uint32_t ret = 1;

    if (prompt_player.semaphore == NULL)
    {
        prompt_player.semaphore = xSemaphoreCreateMutex();
    }
    if (prompt_player.semaphore)
    {
        xSemaphoreTake(prompt_player.semaphore, portMAX_DELAY);
    }

    if (!prompt_player.play_queue)
    {
        prompt_player.play_queue = xQueueCreate(5, sizeof(voice_play_info_t));
        if (!prompt_player.play_queue)
        {
            ci_logerr(LOG_CMD_INFO, "not enough memory\n");
        }
    }

    if (!prompt_player.enabled_flag)
    {
        cmd_handle = cmd_info_find_command_by_string("<beep>");
        select_index = -1;
    }

    voice_play_info_t voice_play_info;
    voice_play_info.cmd_handle = cmd_handle;
    voice_play_info.play_done_callback = play_done_callback;
    voice_play_info.select_index = select_index;
    if (select_index == -2)
    {
        voice_play_info.start_index = 1;
        voice_play_info.end_index = 0;
    }
    else
    {
        cmd_info_get_voice_index_from_handle(cmd_handle, &(voice_play_info.start_index), &(voice_play_info.end_index));
    }

    if ((!is_valid_cmd_handle(cmd_handle) && (select_index != -2)) || !prompt_player.play_queue)
    {
        if (play_done_callback)
        {
            play_done_callback(cmd_handle);
        }
        if (prompt_player.semaphore)
        {
            xSemaphoreGive(prompt_player.semaphore);
        }
        return ret;
    }
    if (prompt_player.semaphore)
    {
        xSemaphoreGive(prompt_player.semaphore);
    }
    return ret;
}

uint32_t prompt_play_by_voice_id(uint16_t voice_id, play_done_callback_t play_done_callback, bool preemptive)
{
    return prompt_play_by_cmd_handle(voice_id, -2, play_done_callback, preemptive);
}

uint32_t prompt_play_by_cmd_id(
            uint16_t cmd_id, 
            int select_index, 
            play_done_callback_t play_done_callback,
            bool preemptive)
{
    cmd_handle_t cmd_handle = cmd_info_find_command_by_id(cmd_id);
    return prompt_play_by_cmd_handle(cmd_handle, select_index, play_done_callback, preemptive);
}

uint32_t prompt_play_by_semantic_id(
            uint32_t semantic_id, 
            int select_index, 
            play_done_callback_t play_done_callback,
            bool preemptive)
{
    cmd_handle_t cmd_handle = cmd_info_find_command_by_semantic_id(semantic_id);
    return prompt_play_by_cmd_handle(cmd_handle, select_index, play_done_callback, preemptive);
}

uint32_t prompt_play_by_cmd_string(
            char* cmd_string, 
            int select_index, 
            play_done_callback_t play_done_callback,
            bool preemptive)
{
    cmd_handle_t cmd_handle = cmd_info_find_command_by_string(cmd_string);
    return prompt_play_by_cmd_handle(cmd_handle, select_index, play_done_callback, preemptive);
}


typedef struct multi_id_info_st
{
    uint32_t id;
    uint16_t select_index;
}multi_id_info_t;


uint32_t prompt_play_by_multi_cmd_id(prompt_play_info_t *p_play_info, int number, play_done_callback_t play_done_callback)
{
    uint32_t ret = 1;
    if (prompt_player.semaphore == NULL)
    {
        prompt_player.semaphore = xSemaphoreCreateMutex();
    }
    if (prompt_player.semaphore)
    {
        xSemaphoreTake(prompt_player.semaphore, portMAX_DELAY);
    }
    if (!prompt_player.play_queue)
    {
        prompt_player.play_queue = xQueueCreate(5, sizeof(voice_play_info_t));
    }

    if ((!prompt_player.play_queue) || (!prompt_player.enabled_flag) || (number > MAX_COMBINATION_COUNT))
    {
        if (play_done_callback)
        {
            play_done_callback(0);
        }
        if (prompt_player.semaphore)
        {
            xSemaphoreGive(prompt_player.semaphore);
        }
        return ret;
    }

    voice_play_info_t voice_play_info;
    if (prompt_player.combination_number > 0)     //当前是否正在播报,需要打断
    {
#if SIMPLE_AUDIO_PLAYER_ENABLE
        sap_stop();
#else
        if (RETURN_ERR == pause_play(NULL,NULL))
        {
            vTaskDelay(1);
            pause_play(NULL,NULL);
        }
#endif
        if (prompt_player.semaphore)
        {
            xSemaphoreGive(prompt_player.semaphore);
        }

        int timeout = 2000;        //2秒
        while(prompt_player.combination_number > 0 && timeout > 0)
        {
            timeout--;
            vTaskDelay(1);
        }
        if (prompt_player.semaphore)
        {
            xSemaphoreTake(prompt_player.semaphore, portMAX_DELAY);
        }
    }
    voice_play_info.cmd_handle = 0;
    voice_play_info.select_index = 0;
    voice_play_info.play_done_callback = play_done_callback;    
    voice_play_info.play_done_callback = play_done_callback;    
    ret = voice_play_info_add_to_queue(&voice_play_info);
    prompt_player.combination_number = 0;
    for (int i = 0;i < number;i++)
    {
    	cmd_handle_t cmd_handle = cmd_info_find_command_by_id(p_play_info[i].cmd_id);
        uint8_t select_index = p_play_info[i].select_index;
        uint16_t voice_id_buffer[MAX_COMBINATION_COUNT];
        uint16_t start_index = ((command_info_t*)cmd_handle)->voice_start_index;
        uint16_t end_index = ((command_info_t*)cmd_handle)->voice_end_index;
        uint8_t combination_number = cmd_info_get_voice_index(start_index, end_index, select_index, voice_id_buffer, MAX_COMBINATION_COUNT);
        if (prompt_player.combination_number + combination_number <= MAX_COMBINATION_COUNT)
        {
            get_voice_addr_by_id(voice_id_buffer, &prompt_player.combination_list[prompt_player.combination_number], combination_number);
#if SIMPLE_AUDIO_PLAYER_ENABLE
            for(int j = 0; j < combination_number; j++)
            {
                prompt_player.combination_gain_ratios[prompt_player.combination_number + j] =
                    prompt_gain_ratio_percent(voice_id_buffer[j]);
            }
#endif
            prompt_player.combination_number += combination_number;
        }
    }
    prompt_player.combination_index = 0;

    #if ONE_SHOT_ENABLE
    uint32_t rst = cmd_info_is_wakeup_word(voice_play_info.cmd_handle);
    pause_asr(!rst, !rst);
    #elif USE_AEC_MODULE
    if(CI_SS_CWSL_AEC_MUTE_ON == ciss_get(CI_SS_CWSL_AEC_MUTE_STATE))
    {
        pause_asr(1, 1);
    }
    else
    {
        pause_asr(0, 0);
    }
    #else
    pause_asr(1, 1);
    #endif
	#if SIMPLE_AUDIO_PLAYER_ENABLE
	prompt_play_next_combination();
	#else
    pause_audio_play_prompt(prompt_player.combination_list[prompt_player.combination_index++], 1, combination_callback);
	#endif


    if (prompt_player.semaphore)
    {
        xSemaphoreGive(prompt_player.semaphore);
    }
    ret = 0;
    return ret;
}


uint32_t prompt_is_playing()
{
    if (prompt_player.combination_number > 0)
    {
        return 1;
    }
    else
    {
        return 0;
    }
}

uint32_t prompt_stop_play()
{
    voice_play_info_t voice_play_info;
	#if SIMPLE_AUDIO_PLAYER_ENABLE
	sap_stop();
	#else
    stop_play(NULL,NULL);
	#endif
    int timeout = 2000;
    while(prompt_player.combination_number > 0 && timeout > 0)
    {
        timeout--;
        vTaskDelay(1);
    }
    return 0;
}
