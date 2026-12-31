/****************************************************************************/
/** \file LowVltageProt.c
/** \Author redstoner_35
/** \\Project Xtern Ripper Hyper Boost HV 4S-GaN Edition - For 30V LED
/** \Description 这个文件为顶层应用层逻辑文件。该文件负责实现系统常规、无极调光
以及特殊功能挡位的低电量保护逻辑。并且实现驱动在极亮挡位下的自适应输入MPPT功能以
及供LED管理器查询系统当前降档状态的查询功能。

**	History: 

			  2026年12月18日 13:58   
														 1.调整极亮自适应MPPT的保护逻辑，仅在MPPT成功尝试的
														   极亮电流小于ECO模式时才触发跳档到ECO的逻辑。
														 2.新增额外标志位记录跳档至ECO的动作并显示电池异常。

				2025年12月20日 Initial Release
**	
*****************************************************************************/
/****************************************************************************/
/*	include files
*****************************************************************************/
#include "BattDisplay.h"
#include "ModeControl.h"
#include "LowVoltProt.h"
#include "OutputChannel.h"
#include "SideKey.h"
#include "ADCCfg.h"
#include "SelfTest.h"
#include "TurboICCMAX.h"

/****************************************************************************/
/*	Local pre-processor symbols/macros - for Parameter Definition
****************************************************************************/

//配置极亮的输入MPPT开始启动电池放电不足警告的阈值，单位是1%
#define TurboMPPTAlertRatio 2 	

#define BatteryAlertDelay 10 		//电池警报延迟	
#define BatteryFaultDelay 2 		//电池故障强制跳档/关机的延迟
#define TurboILIMTryCDTime 4 		//每次极亮尝试下调电流的冷却时间（单位是1/8秒）

#define TurboAfterStepBlankTime 20 //极亮触发低亮降档后，暂时屏蔽低亮继续降档的时间(秒)

/****************************************************************************/
/*	Local pre-processor symbols/macros - for Parameter Parsing
****************************************************************************/

//POWER模式下输入MPPT的电流告警负偏移量（使用整数计算方式实现极亮电流的指定百分比）
#define InputMPPTAlmNegOffset ((TurboICCMAX/100)*TurboMPPTAlertRatio)  
#define InputMPPTRawCurrentVal (TurboICCMAX-InputMPPTAlmNegOffset)
#define InputMPPTAlertThershold CalcIREFValue(InputMPPTRawCurrentVal)  

//ECO模式下输入MPPT的电流告警负偏移量（使用整数计算方式实现极亮电流的指定百分比）
#define InuputMPPTECOAlmNegOffset ((ECOTurboICCMAX/100)*TurboMPPTAlertRatio)
#define InputMPPTRawECOCurrentVal (ECOTurboICCMAX-InuputMPPTECOAlmNegOffset)
#define InputMPPTAlertThersholdECO CalcIREFValue(InputMPPTRawECOCurrentVal)   

//极亮触发电量不足降档之后，禁止继续降档等待电量回升的逻辑
#define TurboStepDownBlackTime (TurboAfterStepBlankTime*8)

#if (InputMPPTRawECOCurrentVal >= ECOTurboICCMAX)
	//检测到异常数值时阻止编译通过
	#error "Error 016:Negative Current Offset Of Input MPPT(ECO Mode) is out of range."
#endif

#if (InputMPPTRawCurrentVal >= TurboICCMAX)
	//检测到异常数值时阻止编译通过
	#error "Error 015:Negative Current Offset Of Input MPPT(Power Mode) is out of range."
#endif

#if (TurboStepDownBlackTime > 0xFF)
	#error "Error : Invalid Blanking time after Turbo Steped Down."
#endif

/****************************************************************************/
/*	Local variable and Flag definitions('static')
****************************************************************************/
static xdata unsigned char BattAlertTimer; //电池低电压告警处理
static bit IsFallbackToECO=0;                //触发ECO保护
static xdata unsigned char RampCurrentRiseAttmTIM; //无极调光恢复电流的计时器	
static xdata unsigned char TurboStepDownPauseLVTIM=0;  //极亮低电量触发，降档至高亮后自动复位的计时器
static unsigned char MPPTStepdownWaitTimer; //MPPT下调极亮等待的计时器

/****************************************************************************/
/*	Global variable definitions(declared in header file with 'extern')
****************************************************************************/
xdata int TurboILIM; 						//极亮电流限制
xdata float BeforeRawBattVolt; 	//开启极亮前的电池电压

/****************************************************************************/
/*	Function implementation - local('static')
****************************************************************************/	

//低电量保护函数
static void StartBattAlertTimer(void)
	{
	//启动定时器
	if(!BattAlertTimer)BattAlertTimer=1;
	}	

/****************************************************************************/
/* Global	Function implementation - Low Voltage Protect Logic handler and 
	 timing handler for Other Mode
****************************************************************************/		
	
//电池低电量报警处理函数
void BattAlertTIMHandler(void)
	{
	if(TurboStepDownPauseLVTIM)TurboStepDownPauseLVTIM--;
	//MPPT下调判断
	if(MPPTStepdownWaitTimer)MPPTStepdownWaitTimer--;
	//无极调光警报定时
	if(RampCurrentRiseAttmTIM&&RampCurrentRiseAttmTIM<9)RampCurrentRiseAttmTIM++;
	//电量警报
	if(BattAlertTimer&&BattAlertTimer<(BatteryAlertDelay+1))BattAlertTimer++;
	}	
	
//电池低电量保护函数
void BatteryLowAlertProcess(bool IsNeedToShutOff,ModeIdxDef ModeJump)
	{
	unsigned char Thr=BatteryFaultDelay;
	bit IsChangingGear;
	//获取手电按键的状态
	if(getSideKey1HEvent())IsChangingGear=1;
	else IsChangingGear=getSideKeyHoldEvent();	

	//控制计时器启停
	if(!IsBatteryFault) //电池没有发生低压故障
		{
		Thr=BatteryAlertDelay; //没有故障可以慢一点降档
			
		//刚触发极亮降档处理，为了避免刚极亮完电池电压被拉的过低触发保护，暂停降档处理
		if(TurboStepDownPauseLVTIM)
			{
			//电池电压已经在极亮后回升到了当前挡位的保护阈值，清除计时器
			if(!IsBatteryAlert)TurboStepDownPauseLVTIM=0;
			BattAlertTimer=0;//重置定时器至初始值
			}		
		//当前在换挡阶段或者没有告警，停止计时器,否则启动
		else if(!IsBatteryAlert||IsChangingGear)BattAlertTimer=0;
		else StartBattAlertTimer();
		}
  else StartBattAlertTimer();//发生低压告警立即启动定时器
		
	//定时器计时已满，执行对应的动作
	if(BattAlertTimer>Thr)
		{
		//当前挡位处于需要在触发低电量保护时主动关机的状态	
		if(IsNeedToShutOff)ReturnToOFFState();
		//当前处于换挡模式不允许执行降档但是需要判断电池是否过低然后强制关闭
		else if(IsChangingGear&&IsBatteryFault)ReturnToOFFState();
		//不需要关机，触发换挡动作
		else
			{
			BattAlertTimer=0;//重置定时器至初始值
			SwitchToGear(ModeJump); //复位到指定挡位
			}
		}
	}			
	
/****************************************************************************/
/* Global	Function implementation - Low Voltage Protect Logic handler and 
	 Input Auto MPPT Tracking handler for Turbo Mode
****************************************************************************/		
	
//计算极亮挡位电流的限制值
void CalcTurboILIM(void)
	{
	TurboILIM=QueryCurrentGearILED(); //默认上限按照目标电流去取
	if(CurrentMode->ModeIdx!=Mode_Turbo)return; //非极亮挡位不重置MPPT
	
	//ECO模式开启时使用低电流作为极亮MAX
	if(!IsPowerModeEnabled)TurboILIM=CalcIREFValue(ECOTurboICCMAX); 
	
	IsCurrentRampUp=0; //复位标志位重置MPPT系统
	
	//切换到极亮之前取样电池实时电压并减去允许压差（3.1V）作为实时采样值
	BeforeRawBattVolt=Data.RawBattVolt-3.10; 
	}	
	
//极亮挡位进行MPPT输入监测和低电量保护的处理
void TurboLVILIMProcess(void)	
	{
	//电流协商结束，除能采样缓存
  if(IsCurrentRampUp)BeforeRawBattVolt=-10;		
	
	//电池电压低且MPPT协商已结束,执行正常低电量判断
	if(IsBatteryAlert&&IsCurrentRampUp)	
		{
		//启动定时器并开始计时
		StartBattAlertTimer();
		if(BattAlertTimer<BatteryAlertDelay)return;
		//时间到，立即换挡
		BattAlertTimer=0;	
		TurboStepDownPauseLVTIM=TurboStepDownBlackTime;
		SwitchToGear(IsRampEnabled?Mode_Ramp:Mode_High);
		}
	//触发输入限流,立即停止MPPT协商
	else if(IsInputLimited)
		{
		//MPPT协商已停止，进行输入限流下调判断
		if(IsCurrentRampUp)
			{
			//刚完成一次调整，需要等待ADC采样新的输入结果之后输入限流bit才会刷新，所以要倒计时
			if(MPPTStepdownWaitTimer)return;
			//计时结束，开始下调
			TurboILIM-=CalcIREFValue(50);
			MPPTStepdownWaitTimer=2; //每次下调减少50mA，等待0.25秒
			//判断电流是否仍在极亮区间内
			if(TurboILIM>CalcIREFValue(11000))return;
			//尝试到13A仍然无法满足极亮，退出极亮
			TurboILIM=CalcIREFValue(11000);
			SwitchToGear(IsRampEnabled?Mode_Ramp:Mode_High);
			}
		//在电流RampUp的过程中如果触发输入限流则立即将当前电流值设置为极亮限流
		else if(CurrentBuf<QueryCurrentGearILED())
			{
			//输入电池电压接近满电且尝试的电流已经低于ECO模式，说明电池无法支撑，关闭Power模式
			if(BeforeRawBattVolt>13.5&&CurrentBuf<CalcIREFValue(ECOTurboICCMAX))
			  {
        if(IsPowerModeEnabled)IsFallbackToECO=1;	 //当前是Power，触发警报提示电池放电不足				
			  IsPowerModeEnabled=0;
				}
			//执行解除爬升的处理	
			MPPTStepdownWaitTimer=8; //MPPT协商停止，等待1秒的消隐间隔之后再进行输入限流判断
 			TurboILIM=CurrentBuf; //使用当前应用的电流作为极亮电流限制
			IsCurrentRampUp=1; //强制set标记位，标记MPPT试探停止
			}
		}
	//没有告警，复位定时器
	else BattAlertTimer=0;
	}

/****************************************************************************/
/* Global	Function implementation - Low Voltage Protect Logic handler for
	 Ramp(Stepless adjustment) mode
****************************************************************************/			
	
//无极调光开机时恢复低压保护限流的处理	
void RampRestoreLVProtToMax(void)
	{
	if(IsBatteryAlert||IsBatteryFault)return;
	if(BattState==Battery_Plenty)SysCfg.RampCurrentLimit=CurrentMode->Current; //电池电量回升到充足状态，复位电流限制
	}
	
//无极调光的低电压保护
void RampLowVoltHandler(void)
	{
	if(!IsBatteryAlert&&!IsBatteryFault)//没有告警
		{
		BattAlertTimer=0;
		if(BattState==Battery_Plenty) //电池电量回升到充足状态，缓慢增加电流限制
			{
	    if(SysCfg.RampCurrentLimit<CurrentMode->Current)
				 {
			   if(!RampCurrentRiseAttmTIM)RampCurrentRiseAttmTIM=1; //启动定时器开始计时
				 else if(RampCurrentRiseAttmTIM<9)return; //时间未到
         RampCurrentRiseAttmTIM=1;
				 if(SysCfg.RampBattThres>CurrentMode->LowVoltThres)SysCfg.RampBattThres=CurrentMode->LowVoltThres; //电压检测达到上限，禁止继续增加
				 else SysCfg.RampBattThres+=50; //电压检测上调50mV
         if(SysCfg.RampCurrentLimit>CurrentMode->Current)SysCfg.RampCurrentLimit=CurrentMode->Current;//增加电流之后检测电流值是否超出允许值
				 else SysCfg.RampCurrentLimit+=250;	//电流上调250mA		 
				 }
			else RampCurrentRiseAttmTIM=0; //已达到电流上限禁止继续增加
			}
		return;
		}
	else RampCurrentRiseAttmTIM=0; //触发警报，复位尝试增加电流的定时器
		
	//刚触发极亮降档处理（没低压关机的前提），为了避免刚极亮完电池电压被拉的过低触发保护，暂停降档处理
	if(!IsBatteryFault&&TurboStepDownPauseLVTIM)
		{
		//电池电压已经在极亮后回升到了当前挡位的保护阈值，清除计时器
		if(!IsBatteryAlert)TurboStepDownPauseLVTIM=0;	
		//复位电池警报计时器并返回
		BattAlertTimer=0;
		return;
		}
	
	//低压告警发生，启动定时器
	StartBattAlertTimer(); //发生命令启动定时器
	if(IsBatteryFault&&BattAlertTimer>4)ReturnToOFFState(); //电池电压低于关机阈值大于0.5秒，立即关闭
	else if(BattAlertTimer>BatteryAlertDelay) //电池挡位触发
		{
		if(SysCfg.RampCurrentLimit>CalcIREFValue(500))SysCfg.RampCurrentLimit-=250; //电流下调250mA
		if(SysCfg.RampBattThres>2750)SysCfg.RampBattThres-=25; //减少25mV
    BattAlertTimer=1;//重置定时器
		}
	}	
	
/****************************************************************************/
/* Global	Function implementation - Stepdown reason Query
****************************************************************************/		
	
//获取系统在极亮模式开启时的功率限制状态
StepDownReasonDef QuerySystemTurboILIMState(void)
	{
	//极亮没有开启，返回OFF State
	if(CurrentMode->ModeIdx!=Mode_Turbo)
	  {
		IsFallbackToECO=0; //复位标志位
		return StepDown_OFF;
		}
	//电池太菜了满足不了Power模式导致驱动掉回去ECO，报警
  if(IsFallbackToECO)return StepDown_BattAlert;		
		
	//触发输入限流保护，指示输入限流激活	
	if(TurboILIM<(IsPowerModeEnabled?InputMPPTAlertThershold:InputMPPTAlertThersholdECO))return StepDown_BattAlert;
	//开启ECO模式，指示ECO模式激活
	if(!IsPowerModeEnabled)return StepDown_ECOModeEnabled;
  //其余情况没有发生电流被限制的情况，返回OFF
	return StepDown_OFF;
	}	
/*********************************  End Of File  ************************************/
